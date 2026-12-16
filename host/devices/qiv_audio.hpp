// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <qiv/abi/qiv_audio_abi.h>
#include <qiv/abi/qiv_ring.h>
#include "vmm/qiv_bus.hpp"

#include <Windows.h>

#include <atomic>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <thread>

namespace qiv::devices {

struct QivAudioConfig {
    bool enable_wasapi = true;
    bool prefer_low_latency = true;
    bool initial_muted = false;
};

struct WasapiWritePlan {
    uint32_t pcm_frames = 0u;
    uint32_t silent_frames = 0u;
};

// Pure period selection helper: picks IAudioClient3 min_period when low latency is requested,
// falling back to default_period (or 480 frames = 10ms @ 48 kHz) on legacy/locked drivers.
[[nodiscard]] uint32_t select_audio_period_frames(
    uint32_t min_period_frames,
    uint32_t default_period_frames,
    bool prefer_low_latency) noexcept;

// Pure WASAPI buffer write planner: writes only available guest frames (avoiding mid-stream
// silence gaps) and injects minimal 1-period silence only on imminent underrun.
[[nodiscard]] WasapiWritePlan plan_wasapi_write(
    uint32_t buffer_frames,
    uint32_t padding_frames,
    uint32_t period_frames,
    uint32_t readable_frames,
    uint32_t max_chunk_frames) noexcept;

// Returns true when an endpoint's shared-mode mix format matches our 48 kHz stereo writer
// directly without requiring WASAPI AUTOCONVERTPCM resampling/bit-depth conversion.
[[nodiscard]] bool is_native_wasapi_mix_format(
    uint32_t sample_rate,
    uint16_t channels,
    uint16_t bits_per_sample,
    bool is_float) noexcept;

// Paravirtualized low-latency audio sink (QIV_DEV_AUDIO) backed by WASAPI IAudioClient3
// (with automatic 10ms fallback and silent drain on headless/unplugged endpoints).
class QivAudioDevice {
public:
    ~QivAudioDevice();

    QivAudioDevice(const QivAudioDevice&) = delete;
    QivAudioDevice& operator=(const QivAudioDevice&) = delete;
    QivAudioDevice(QivAudioDevice&&) = delete;
    QivAudioDevice& operator=(QivAudioDevice&&) = delete;

    [[nodiscard]] static std::expected<std::unique_ptr<QivAudioDevice>, std::string> create(
        qiv::vmm::QivBus& bus,
        const QivAudioConfig& cfg = {});

    void start();
    void stop();
    void set_muted(bool muted) noexcept;

    [[nodiscard]] bool is_muted() const noexcept {
        return muted_.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool is_guest_ready() const noexcept;
    [[nodiscard]] uint32_t active_period_frames() const noexcept {
        return active_period_frames_.load(std::memory_order_acquire);
    }
    [[nodiscard]] uint64_t frames_played() const noexcept {
        return frames_played_.load(std::memory_order_acquire);
    }
    [[nodiscard]] uint64_t underrun_count() const noexcept {
        return underrun_count_.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool using_silent_sink() const noexcept {
        return using_silent_sink_.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool is_failed() const noexcept {
        return failed_.load(std::memory_order_acquire);
    }

private:
    QivAudioDevice() = default;

    void worker_entry() noexcept;
    void worker_loop();
    void fail_device(const char* why) noexcept;
    void drain_silent_chunk() noexcept;

    qiv::vmm::QivBus* bus_ = nullptr;
    qiv::vmm::QivBusAllocation bus_alloc_{};
    QivAudioConfig cfg_{};
    QivAudioControlPage* ctrl_ = nullptr;
    std::optional<qiv::abi::SpscRingView> g2h_ring_;

    HANDLE stop_event_ = nullptr;
    std::atomic<bool> stop_flag_{false};
    std::atomic<bool> failed_{false};
    std::thread worker_thread_;

    std::atomic<uint32_t> active_period_frames_{480u};
    std::atomic<uint64_t> frames_played_{0};
    std::atomic<uint64_t> underrun_count_{0};
    std::atomic<bool> using_silent_sink_{true};
    std::atomic<bool> muted_{false};
};

} // namespace qiv::devices

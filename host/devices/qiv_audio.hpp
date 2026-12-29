// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <qiv/abi/qiv_audio_abi.h>
#include <qiv/abi/qiv_ring.h>
#include <qiv/audio_capture_util.hpp>
#include "vmm/qiv_bus.hpp"

#include <Windows.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <vector>

namespace qiv::devices {

using qiv::audio::compute_effective_audio_mute;
using qiv::audio::convert_capture_pcm_to_48k_s16le;

struct AudioEndpointInfo {
    std::string id;
    std::string friendly_name;
    bool is_default = false;
};

// Enumerates active Windows WASAPI render (capture == false) or capture (capture == true) endpoints.
[[nodiscard]] std::vector<AudioEndpointInfo> enumerate_audio_endpoints(bool capture);

struct QivAudioConfig {
    bool enable_wasapi = true;
    bool prefer_low_latency = true;
    bool initial_muted = false;
    bool enable_capture = true;
    std::string output_endpoint_id = "default";
    std::string input_endpoint_id = "default";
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

// Bidirectional paravirtualized low-latency audio device (QIV_DEV_AUDIO) backed by WASAPI:
// - Playback (g2h): IAudioClient3 minimal period + MMCSS "Pro Audio", silent fallback on headless hosts.
// - Capture  (h2g): On-demand IAudioCaptureClient opened strictly while guest capture_state == RUNNING
//                   (0.0% idle CPU and zero OS mic indicator when idle).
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
    void set_minimized_muted(bool muted) noexcept;
    void set_output_endpoint(std::string endpoint_id);
    void set_input_endpoint(std::string endpoint_id);

#if defined(QIV_ENABLE_TEST_HOOKS) && QIV_ENABLE_TEST_HOOKS
    // Test-only deterministic capture sine generator (0 = normal WASAPI microphone capture).
    void set_test_capture_tone_hz(uint32_t hz) noexcept;
#endif

    [[nodiscard]] bool is_muted() const noexcept {
        return muted_.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool is_minimized_muted() const noexcept {
        return minimized_muted_.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool is_effectively_muted() const noexcept {
        return compute_effective_audio_mute(
            muted_.load(std::memory_order_acquire),
            minimized_muted_.load(std::memory_order_acquire));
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
    [[nodiscard]] bool is_capture_active() const noexcept {
        return capture_active_.load(std::memory_order_acquire);
    }
    [[nodiscard]] uint64_t frames_captured() const noexcept {
        return frames_captured_.load(std::memory_order_acquire);
    }
    [[nodiscard]] uint64_t capture_overruns() const noexcept {
        return capture_overruns_.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool is_failed() const noexcept {
        return failed_.load(std::memory_order_acquire);
    }

#if defined(QIV_ENABLE_TEST_HOOKS) && QIV_ENABLE_TEST_HOOKS
    [[nodiscard]] QivAudioControlPage* control_page_for_test() const noexcept { return ctrl_; }
    void notify_doorbell_for_test() noexcept {
        if (bus_alloc_.doorbell_event != nullptr) {
            SetEvent(bus_alloc_.doorbell_event);
        }
    }
    [[nodiscard]] size_t pop_capture_for_test(std::span<std::byte> out) noexcept {
        return h2g_ring_.has_value() ? (h2g_ring_->pop(out) / QIV_AUDIO_BYTES_PER_FRAME) : 0u;
    }
    [[nodiscard]] uint32_t output_endpoint_generation_for_test() const noexcept {
        return output_endpoint_gen_.load(std::memory_order_acquire);
    }
    [[nodiscard]] uint32_t input_endpoint_generation_for_test() const noexcept {
        return input_endpoint_gen_.load(std::memory_order_acquire);
    }
#endif

private:
    QivAudioDevice() = default;

    void worker_entry() noexcept;
    void worker_loop();
    void capture_entry() noexcept;
    void capture_loop();
    void push_capture_frames(std::span<const int16_t> stereo_frames) noexcept;
    void fail_device(const char* why) noexcept;
    void drain_silent_chunk() noexcept;
    [[nodiscard]] std::string current_output_endpoint_id() const;
    [[nodiscard]] std::string current_input_endpoint_id() const;

    qiv::vmm::QivBus* bus_ = nullptr;
    qiv::vmm::QivBusAllocation bus_alloc_{};
    QivAudioConfig cfg_{};
    QivAudioControlPage* ctrl_ = nullptr;
    std::optional<qiv::abi::SpscRingView> g2h_ring_;
    std::optional<qiv::abi::SpscRingView> h2g_ring_;

    HANDLE stop_event_ = nullptr;
    HANDLE capture_wake_event_ = nullptr;
    std::atomic<bool> stop_flag_{false};
    std::atomic<bool> failed_{false};
    std::thread worker_thread_;
    std::thread capture_thread_;

    mutable std::mutex endpoint_mu_;
    std::string output_endpoint_id_ = "default";
    std::string input_endpoint_id_ = "default";
    std::atomic<uint32_t> output_endpoint_gen_{0u};
    std::atomic<uint32_t> input_endpoint_gen_{0u};

    std::atomic<uint32_t> active_period_frames_{480u};
    std::atomic<uint64_t> frames_played_{0};
    std::atomic<uint64_t> underrun_count_{0};
    std::atomic<bool> using_silent_sink_{true};
    std::atomic<bool> muted_{false};
    std::atomic<bool> minimized_muted_{false};

    std::atomic<bool> capture_active_{false};
    std::atomic<uint64_t> frames_captured_{0};
    std::atomic<uint64_t> capture_overruns_{0};
#if defined(QIV_ENABLE_TEST_HOOKS) && QIV_ENABLE_TEST_HOOKS
    std::atomic<uint32_t> test_capture_tone_hz_{0u};
#endif
};

} // namespace qiv::devices

// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <qiv/abi/qiv_camera_abi.h>
#include "vmm/qiv_bus.hpp"

#include <Windows.h>

#include <atomic>
#include <cstdint>
#include <expected>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <vector>

namespace qiv::devices {

struct QivCameraConfig {
    std::string initial_source = "auto_webcam";
    std::string initial_media_path;
};

// Host paravirtual camera device on QivBus (QIV_DEV_CAMERA = 7).
// Strict on-demand privacy & zero-idle budget: opens physical webcam or screen-region
// overlay ONLY while guest sets stream_state == QIV_CAMERA_STATE_RUNNING and releases
// all handles immediately (<= 250 ms) upon STOP, HAL crash, or VM teardown.
class QivCameraDevice {
public:
    ~QivCameraDevice();

    QivCameraDevice(const QivCameraDevice&) = delete;
    QivCameraDevice& operator=(const QivCameraDevice&) = delete;
    QivCameraDevice(QivCameraDevice&&) = delete;
    QivCameraDevice& operator=(QivCameraDevice&&) = delete;

    [[nodiscard]] static std::expected<std::unique_ptr<QivCameraDevice>, std::string> create(
        qiv::vmm::QivBus& bus,
        const QivCameraConfig& cfg = {});

    void start();
    void stop();

    // Hot-switches source live without VM restart:
    // "auto_webcam", "virtual", "screen_region", "image_file", "video_file", or "webcam:<id>".
    void set_source(std::string source_id);
    void set_source(std::string source_id, std::string media_path);
    [[nodiscard]] std::string current_source() const;
    [[nodiscard]] std::string current_media_path() const;

    // Deterministic synthetic NV12 frame override for automated hardware gate verification.
    void set_synthetic_test_frame(std::span<const uint8_t> nv12_bytes, uint32_t width, uint32_t height);
    void clear_synthetic_test_frame();

    [[nodiscard]] bool is_capture_active() const noexcept {
        return capture_active_.load(std::memory_order_acquire);
    }
    [[nodiscard]] uint64_t frames_published() const noexcept {
        return frames_published_.load(std::memory_order_acquire);
    }
    [[nodiscard]] uint64_t media_open_attempts() const noexcept {
        return media_open_attempts_.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool is_guest_ready() const noexcept;
    [[nodiscard]] bool is_failed() const noexcept {
        return failed_.load(std::memory_order_acquire);
    }

    [[nodiscard]] QivCameraControlPage* control_page_for_test() const noexcept { return ctrl_; }
    [[nodiscard]] uint32_t doorbell_offset_for_test() const noexcept {
        return bus_alloc_.doorbell_offset;
    }

private:
    QivCameraDevice() = default;

    void worker_entry() noexcept;
    void worker_loop();
    void fail_device(const char* why) noexcept;
    void publish_metadata(
        uint32_t slot,
        uint32_t width,
        uint32_t height,
        uint32_t stride,
        uint64_t timestamp_ns) noexcept;
    void set_virtual_scene_fallback() noexcept;

    qiv::vmm::QivBus* bus_ = nullptr;
    qiv::vmm::QivBusAllocation bus_alloc_{};
    QivCameraControlPage* ctrl_ = nullptr;
    HANDLE stop_event_ = nullptr;
    HANDLE wake_event_ = nullptr;

    mutable std::mutex state_mu_;
    std::string source_id_ = "auto_webcam";
    std::string media_path_;
    uint64_t source_generation_ = 1ULL;
    std::vector<uint8_t> synthetic_nv12_;
    uint32_t synthetic_w_ = 0u;
    uint32_t synthetic_h_ = 0u;

    std::atomic<bool> stop_flag_{false};
    std::atomic<bool> failed_{false};
    std::atomic<bool> capture_active_{false};
    std::atomic<uint64_t> frames_published_{0ULL};
    std::atomic<uint64_t> media_open_attempts_{0ULL};
    uint32_t next_slot_ = 0u;
    std::thread worker_thread_;
};

} // namespace qiv::devices

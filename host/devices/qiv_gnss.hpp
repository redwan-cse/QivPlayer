// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <qiv/abi/qiv_gnss_abi.h>
#include "devices/qiv_gnss_location.hpp"
#include "vmm/qiv_bus.hpp"

#include <Windows.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace qiv::devices {

struct QivGnssConfig {
    std::string mode = "fixed"; // "fixed" or "gpx"
    std::string preset_id = "san_francisco";
    double latitude_deg = 37.7749;
    double longitude_deg = -122.4194;
    double altitude_m = 16.0;
    std::string gpx_path;
    double gpx_speed_mps = 10.0;
    bool gpx_loop = true;
};

// Host paravirtual GNSS (GPS) device on QivBus (QIV_DEV_GNSS = 8).
// Privacy-first & zero-idle contract: never queries host OS geolocation APIs, and
// publishes fixes / raises IRQs strictly while guest sets stream_state == RUNNING.
class QivGnssDevice {
public:
    ~QivGnssDevice();

    QivGnssDevice(const QivGnssDevice&) = delete;
    QivGnssDevice& operator=(const QivGnssDevice&) = delete;
    QivGnssDevice(QivGnssDevice&&) = delete;
    QivGnssDevice& operator=(QivGnssDevice&&) = delete;

    [[nodiscard]] static std::expected<std::unique_ptr<QivGnssDevice>, std::string> create(
        qiv::vmm::QivBus& bus,
        const QivGnssConfig& cfg = {});

    // Detached constructor for deterministic non-WHPX unit & ASan testing of the exact
    // worker loop, seqlock writer, interval clamping, hot-switch, and GPX playback.
    [[nodiscard]] static std::expected<std::unique_ptr<QivGnssDevice>, std::string> create_detached(
        QivGnssControlPage* ctrl,
        HANDLE doorbell_event,
        std::function<void()> on_irq,
        const QivGnssConfig& cfg = {});

    void start();
    void stop();

    // Hot-switches fixed coordinates live without restarting the VM. Rejects NaN/Inf/out-of-range.
    [[nodiscard]] bool set_fixed_location(double lat_deg, double lon_deg, double alt_m);

    // Hot-switches GPX route playback live without restarting the VM.
    [[nodiscard]] bool set_gpx_route(
        std::vector<qiv::gnss::GnssWaypoint> route,
        double speed_mps,
        bool loop);

    // Applies a full persisted QivGnssConfig (fixed preset/manual or GPX file path).
    void apply_config(const QivGnssConfig& cfg);

    [[nodiscard]] QivGnssConfig current_config() const;
    [[nodiscard]] bool is_streaming() const noexcept {
        return streaming_.load(std::memory_order_acquire);
    }
    [[nodiscard]] uint64_t fixes_published() const noexcept {
        return fixes_published_.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool is_guest_ready() const noexcept;
    [[nodiscard]] bool is_failed() const noexcept {
        return failed_.load(std::memory_order_acquire);
    }

    [[nodiscard]] QivGnssControlPage* control_page_for_test() const noexcept { return ctrl_; }
    [[nodiscard]] uint32_t doorbell_offset_for_test() const noexcept {
        return bus_alloc_.doorbell_offset;
    }

private:
    QivGnssDevice() = default;

    [[nodiscard]] static std::expected<std::unique_ptr<QivGnssDevice>, std::string> init_common(
        std::unique_ptr<QivGnssDevice> dev,
        const QivGnssConfig& cfg);

    void worker_entry() noexcept;
    void worker_loop();
    void fail_device(const char* why) noexcept;
    void publish_fix_now(std::chrono::steady_clock::time_point now) noexcept;
    void raise_irq() noexcept;

    qiv::vmm::QivBus* bus_ = nullptr;
    qiv::vmm::QivBusAllocation bus_alloc_{};
    QivGnssControlPage* ctrl_ = nullptr;
    HANDLE doorbell_event_ = nullptr; // Non-owning (owned by QivBus or test caller)
    std::function<void()> detached_irq_cb_;
    HANDLE stop_event_ = nullptr;
    HANDLE wake_event_ = nullptr;

    mutable std::mutex state_mu_;
    QivGnssConfig cfg_{};
    std::vector<qiv::gnss::GnssWaypoint> gpx_route_;
    std::chrono::steady_clock::time_point route_epoch_{};
    uint64_t location_generation_ = 1ULL;

    std::atomic<bool> stop_flag_{false};
    std::atomic<bool> failed_{false};
    std::atomic<bool> streaming_{false};
    std::atomic<uint64_t> fixes_published_{0ULL};
    uint32_t seq_counter_ = 0u;
    std::thread worker_thread_;
};

} // namespace qiv::devices

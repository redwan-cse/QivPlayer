// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "devices/qiv_gnss.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <utility>

namespace qiv::devices {

namespace {

int64_t epoch_now_ms() noexcept {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

uint64_t steady_now_ns(std::chrono::steady_clock::time_point tp) noexcept {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(tp.time_since_epoch()).count());
}

std::expected<std::string, std::string> read_bounded_file(const std::filesystem::path& path, size_t max_bytes) {
    std::error_code ec;
    const auto sz = std::filesystem::file_size(path, ec);
    if (ec) {
        return std::unexpected("Unable to stat GPX file");
    }
    if (sz == 0ULL || sz > max_bytes) {
        return std::unexpected("GPX file is empty or exceeds 4 MiB safety limit");
    }
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) {
        return std::unexpected("Unable to open GPX file");
    }
    std::string out(static_cast<size_t>(sz), '\0');
    if (!ifs.read(out.data(), static_cast<std::streamsize>(sz))) {
        return std::unexpected("Unable to read GPX file");
    }
    return out;
}

} // namespace

QivGnssDevice::~QivGnssDevice() {
    stop();
    if (wake_event_ != nullptr) {
        CloseHandle(wake_event_);
        wake_event_ = nullptr;
    }
    if (stop_event_ != nullptr) {
        CloseHandle(stop_event_);
        stop_event_ = nullptr;
    }
}

std::expected<std::unique_ptr<QivGnssDevice>, std::string> QivGnssDevice::init_common(
    std::unique_ptr<QivGnssDevice> dev,
    const QivGnssConfig& cfg) {
    dev->stop_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    dev->wake_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (dev->stop_event_ == nullptr || dev->wake_event_ == nullptr) {
        return std::unexpected("QivGnssDevice: CreateEventW failed");
    }

    std::memset(dev->ctrl_, 0, sizeof(QivGnssControlPage));
    dev->ctrl_->magic = QIV_GNSS_MAGIC;
    dev->ctrl_->version = QIV_GNSS_VERSION;
    dev->ctrl_->stream_state = QIV_GNSS_STATE_STOPPED;
    dev->ctrl_->req_min_interval_ms = QIV_GNSS_DEFAULT_INTERVAL_MS;
    dev->ctrl_->fix_seq = 0u;
    dev->apply_config(cfg);
    std::atomic_ref<uint32_t>(dev->ctrl_->host_ready).store(1u, std::memory_order_release);
    return dev;
}

std::expected<std::unique_ptr<QivGnssDevice>, std::string> QivGnssDevice::create(
    qiv::vmm::QivBus& bus,
    const QivGnssConfig& cfg) {
    auto bus_res = bus.register_device(
        QIV_DEV_GNSS,
        QIV_GNSS_RING_SIZE,
        QIV_GNSS_AUX_SIZE,
        0ULL);
    if (!bus_res.has_value()) {
        return std::unexpected(bus_res.error());
    }

    auto dev = std::unique_ptr<QivGnssDevice>(new QivGnssDevice());
    dev->bus_ = &bus;
    dev->bus_alloc_ = *bus_res;
    dev->doorbell_event_ = dev->bus_alloc_.doorbell_event;
    std::memset(dev->bus_alloc_.ring_host_ptr, 0, static_cast<size_t>(dev->bus_alloc_.ring_size));
    dev->ctrl_ = reinterpret_cast<QivGnssControlPage*>(dev->bus_alloc_.aux_host_ptr);
    return init_common(std::move(dev), cfg);
}

std::expected<std::unique_ptr<QivGnssDevice>, std::string> QivGnssDevice::create_detached(
    QivGnssControlPage* ctrl,
    HANDLE doorbell_event,
    std::function<void()> on_irq,
    const QivGnssConfig& cfg) {
    if (ctrl == nullptr || doorbell_event == nullptr) {
        return std::unexpected("QivGnssDevice::create_detached: null ctrl or doorbell handle");
    }
    auto dev = std::unique_ptr<QivGnssDevice>(new QivGnssDevice());
    dev->ctrl_ = ctrl;
    dev->doorbell_event_ = doorbell_event;
    dev->detached_irq_cb_ = std::move(on_irq);
    return init_common(std::move(dev), cfg);
}

void QivGnssDevice::start() {
    if (worker_thread_.joinable()) {
        return;
    }
    stop_flag_.store(false, std::memory_order_release);
    ResetEvent(stop_event_);
    worker_thread_ = std::thread([this]() { worker_entry(); });
}

void QivGnssDevice::stop() {
    stop_flag_.store(true, std::memory_order_release);
    if (stop_event_ != nullptr) {
        SetEvent(stop_event_);
    }
    if (wake_event_ != nullptr) {
        SetEvent(wake_event_);
    }
    if (doorbell_event_ != nullptr) {
        SetEvent(doorbell_event_);
    }
    if (worker_thread_.joinable()) {
        worker_thread_.join();
    }
    streaming_.store(false, std::memory_order_release);
}

bool QivGnssDevice::set_fixed_location(double lat_deg, double lon_deg, double alt_m) {
    if (!qiv::gnss::is_valid_lat_lon(lat_deg, lon_deg)) {
        return false;
    }
    const double clean_alt = std::isfinite(alt_m)
        ? std::clamp(alt_m, qiv::gnss::kMinAltitudeMeters, qiv::gnss::kMaxAltitudeMeters)
        : 0.0;
    {
        std::lock_guard lock(state_mu_);
        cfg_.mode = "fixed";
        cfg_.latitude_deg = lat_deg;
        cfg_.longitude_deg = lon_deg;
        cfg_.altitude_m = clean_alt;
        gpx_route_.clear();
        ++location_generation_;
    }
    if (wake_event_ != nullptr) {
        SetEvent(wake_event_);
    }
    return true;
}

bool QivGnssDevice::set_gpx_route(
    std::vector<qiv::gnss::GnssWaypoint> route,
    double speed_mps,
    bool loop) {
    if (route.empty() || route.size() > qiv::gnss::kMaxGpxWaypoints) {
        return false;
    }
    for (const auto& pt : route) {
        if (!qiv::gnss::is_valid_lat_lon(pt.latitude_deg, pt.longitude_deg)) {
            return false;
        }
    }
    const double clean_speed = std::isfinite(speed_mps)
        ? std::clamp(speed_mps, qiv::gnss::kMinGpxSpeedMps, qiv::gnss::kMaxGpxSpeedMps)
        : 10.0;
    {
        std::lock_guard lock(state_mu_);
        cfg_.mode = "gpx";
        cfg_.gpx_speed_mps = clean_speed;
        cfg_.gpx_loop = loop;
        gpx_route_ = std::move(route);
        route_epoch_ = std::chrono::steady_clock::now();
        ++location_generation_;
    }
    if (wake_event_ != nullptr) {
        SetEvent(wake_event_);
    }
    return true;
}

void QivGnssDevice::apply_config(const QivGnssConfig& cfg) {
    QivGnssConfig clean = cfg;
    if (!qiv::gnss::is_valid_lat_lon(clean.latitude_deg, clean.longitude_deg)) {
        const auto* preset = qiv::gnss::find_city_preset(clean.preset_id);
        if (preset == nullptr) {
            preset = qiv::gnss::find_city_preset("san_francisco");
        }
        clean.latitude_deg = preset->latitude_deg;
        clean.longitude_deg = preset->longitude_deg;
        clean.altitude_m = preset->altitude_m;
    }
    clean.altitude_m = std::isfinite(clean.altitude_m)
        ? std::clamp(clean.altitude_m, qiv::gnss::kMinAltitudeMeters, qiv::gnss::kMaxAltitudeMeters)
        : 0.0;
    clean.gpx_speed_mps = std::isfinite(clean.gpx_speed_mps)
        ? std::clamp(clean.gpx_speed_mps, qiv::gnss::kMinGpxSpeedMps, qiv::gnss::kMaxGpxSpeedMps)
        : 10.0;

    std::vector<qiv::gnss::GnssWaypoint> parsed_route;
    if (clean.mode == "gpx" && !clean.gpx_path.empty()) {
        const std::filesystem::path gpx_fs_path(
            std::u8string_view(
                reinterpret_cast<const char8_t*>(clean.gpx_path.data()),
                clean.gpx_path.size()));
        const auto raw = read_bounded_file(gpx_fs_path, qiv::gnss::kMaxGpxBytes);
        if (raw.has_value()) {
            auto route_res = qiv::gnss::parse_gpx_route(*raw);
            if (route_res.has_value()) {
                parsed_route = std::move(*route_res);
            }
        }
        if (parsed_route.empty()) {
            clean.mode = "fixed";
        }
    } else {
        clean.mode = "fixed";
    }

    {
        std::lock_guard lock(state_mu_);
        cfg_ = std::move(clean);
        gpx_route_ = std::move(parsed_route);
        route_epoch_ = std::chrono::steady_clock::now();
        ++location_generation_;
    }
    if (wake_event_ != nullptr) {
        SetEvent(wake_event_);
    }
}

QivGnssConfig QivGnssDevice::current_config() const {
    std::lock_guard lock(state_mu_);
    return cfg_;
}

bool QivGnssDevice::is_guest_ready() const noexcept {
    if (ctrl_ == nullptr) {
        return false;
    }
    return std::atomic_ref<uint32_t>(ctrl_->guest_ready).load(std::memory_order_acquire) != 0u;
}

void QivGnssDevice::raise_irq() noexcept {
    if (bus_ != nullptr) {
        bus_->raise_device_irq(bus_alloc_.slot);
    } else if (detached_irq_cb_) {
        detached_irq_cb_();
    }
}

void QivGnssDevice::publish_fix_now(std::chrono::steady_clock::time_point now) noexcept {
    if (ctrl_ == nullptr) {
        return;
    }

    QivGnssFix fix{};
    {
        std::lock_guard lock(state_mu_);
        if (cfg_.mode == "gpx" && !gpx_route_.empty()) {
            const double elapsed_sec =
                std::chrono::duration<double>(now - route_epoch_).count();
            const auto sample = qiv::gnss::sample_gpx_route(
                gpx_route_, elapsed_sec, cfg_.gpx_speed_mps, cfg_.gpx_loop);
            fix.latitude_deg = sample.point.latitude_deg;
            fix.longitude_deg = sample.point.longitude_deg;
            fix.altitude_m = sample.point.altitude_m;
            fix.speed_mps = sample.speed_mps;
            fix.bearing_deg = sample.bearing_deg;
        } else {
            fix.latitude_deg = cfg_.latitude_deg;
            fix.longitude_deg = cfg_.longitude_deg;
            fix.altitude_m = cfg_.altitude_m;
            fix.speed_mps = 0.0f;
            fix.bearing_deg = 0.0f;
        }
    }

    fix.flags = QIV_GNSS_FIX_VALID |
                QIV_GNSS_FIX_HAS_LAT_LONG |
                QIV_GNSS_FIX_HAS_ALTITUDE |
                QIV_GNSS_FIX_HAS_SPEED |
                QIV_GNSS_FIX_HAS_BEARING |
                QIV_GNSS_FIX_HAS_HORIZONTAL_ACCURACY |
                QIV_GNSS_FIX_HAS_VERTICAL_ACCURACY |
                QIV_GNSS_FIX_HAS_SPEED_ACCURACY |
                QIV_GNSS_FIX_HAS_BEARING_ACCURACY;
    fix.horizontal_accuracy_m = 4.0f;
    fix.vertical_accuracy_m = 6.0f;
    fix.speed_accuracy_mps = 0.3f;
    fix.bearing_accuracy_deg = 2.5f;
    fix.utc_timestamp_ms = epoch_now_ms();
    fix.host_monotonic_ns = steady_now_ns(now);
    fix.sv_used_count = 8u;
    fix = qiv::gnss::sanitize_gnss_fix(fix);

    // Seqlock publication: odd while writing, even when complete, then raise guest IRQ.
    const uint32_t odd_seq = seq_counter_ + 1u;
    const uint32_t even_seq = seq_counter_ + 2u;
    fix.fix_seq = even_seq;

    std::atomic_ref<uint32_t> seq_ref(ctrl_->fix_seq);
    seq_ref.store(odd_seq, std::memory_order_release);
    std::atomic_thread_fence(std::memory_order_release);
    std::memcpy(&ctrl_->latest_fix, &fix, sizeof(fix));
    std::atomic_thread_fence(std::memory_order_release);
    seq_ref.store(even_seq, std::memory_order_release);

    seq_counter_ = even_seq;
    fixes_published_.fetch_add(1ULL, std::memory_order_release);
    raise_irq();
}

void QivGnssDevice::fail_device(const char* why) noexcept {
    failed_.store(true, std::memory_order_release);
    streaming_.store(false, std::memory_order_release);
    if (ctrl_ != nullptr) {
        std::atomic_ref<uint32_t>(ctrl_->host_ready).store(0u, std::memory_order_release);
    }
    std::fprintf(stderr, "[QivGnss] worker stopped on error: %s\n", why ? why : "unknown");
}

void QivGnssDevice::worker_entry() noexcept {
    try {
        worker_loop();
    } catch (const std::exception& e) {
        fail_device(e.what());
    } catch (...) {
        fail_device("unknown exception");
    }
}

void QivGnssDevice::worker_loop() {
    HANDLE wait_handles[3] = {stop_event_, wake_event_, doorbell_event_};
    bool was_running = false;
    uint64_t last_gen = 0ULL;
    auto next_due = std::chrono::steady_clock::now();

    while (!stop_flag_.load(std::memory_order_acquire)) {
        const uint32_t state =
            std::atomic_ref<uint32_t>(ctrl_->stream_state).load(std::memory_order_acquire);
        if (state != QIV_GNSS_STATE_RUNNING) {
            if (was_running) {
                was_running = false;
                streaming_.store(false, std::memory_order_release);
                // Wake any guest thread blocked in QIV_GNSS_IOC_WAIT_FIX so stop is immediate.
                raise_irq();
            }
            (void)WaitForMultipleObjects(3u, wait_handles, FALSE, INFINITE);
            continue;
        }

        const auto now = std::chrono::steady_clock::now();
        const uint32_t raw_interval =
            std::atomic_ref<uint32_t>(ctrl_->req_min_interval_ms).load(std::memory_order_acquire);
        const uint32_t interval_ms = qiv::gnss::clamp_gnss_interval_ms(raw_interval);

        uint64_t cur_gen = 0ULL;
        {
            std::lock_guard lock(state_mu_);
            cur_gen = location_generation_;
        }

        const bool just_started = !was_running;
        const bool loc_changed = (cur_gen != last_gen);
        if (just_started) {
            was_running = true;
            streaming_.store(true, std::memory_order_release);
        }

        if (just_started || loc_changed || now >= next_due) {
            last_gen = cur_gen;
            publish_fix_now(now);
            next_due = now + std::chrono::milliseconds(interval_ms);
        }

        const auto rem = next_due - std::chrono::steady_clock::now();
        DWORD wait_ms = 0u;
        if (rem > std::chrono::milliseconds(0)) {
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(rem).count();
            wait_ms = static_cast<DWORD>(std::clamp<int64_t>(ms, 1, static_cast<int64_t>(interval_ms)));
        }
        (void)WaitForMultipleObjects(3u, wait_handles, FALSE, wait_ms);
    }

    streaming_.store(false, std::memory_order_release);
}

} // namespace qiv::devices

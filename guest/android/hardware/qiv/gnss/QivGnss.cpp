// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#define LOG_TAG "QivGnssHal"

#include "QivGnss.hpp"

#include <qiv/abi/qiv_gnss_abi.h>

#include <android-base/logging.h>
#include <log/log.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <string>
#include <sys/ioctl.h>
#include <unistd.h>
#include <vector>

namespace aidl::android::hardware::gnss::qiv {

namespace {

constexpr const char* kQivGnssDevPath = "/dev/qiv_gnss";

int64_t boottime_now_ns() noexcept {
    struct timespec ts {};
    if (clock_gettime(CLOCK_BOOTTIME, &ts) != 0) {
        return 0;
    }
    return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + static_cast<int64_t>(ts.tv_nsec);
}

int64_t realtime_now_ms() noexcept {
    struct timespec ts {};
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) {
        return 0;
    }
    return static_cast<int64_t>(ts.tv_sec) * 1000LL + static_cast<int64_t>(ts.tv_nsec / 1000000L);
}

std::string append_nmea_cs(const char* body) {
    uint8_t x = 0u;
    for (const char* p = body; *p != '\0'; ++p) {
        x ^= static_cast<uint8_t>(*p);
    }
    char out[200]{};
    std::snprintf(out, sizeof(out), "$%s*%02X\r\n", body, static_cast<unsigned>(x));
    return std::string(out);
}

std::string format_gpgga(const QivGnssFix& fix) {
    const time_t sec = static_cast<time_t>(fix.utc_timestamp_ms / 1000LL);
    const unsigned ms = static_cast<unsigned>(std::max<int64_t>(0, fix.utc_timestamp_ms % 1000LL));
    struct tm utc {};
    gmtime_r(&sec, &utc);

    const double abs_lat = std::abs(fix.latitude_deg);
    const int lat_d = static_cast<int>(abs_lat);
    const double lat_m = (abs_lat - static_cast<double>(lat_d)) * 60.0;
    const char lat_h = (fix.latitude_deg >= 0.0) ? 'N' : 'S';

    const double abs_lon = std::abs(fix.longitude_deg);
    const int lon_d = static_cast<int>(abs_lon);
    const double lon_m = (abs_lon - static_cast<double>(lon_d)) * 60.0;
    const char lon_h = (fix.longitude_deg >= 0.0) ? 'E' : 'W';

    char body[160]{};
    std::snprintf(
        body, sizeof(body),
        "GPGGA,%02d%02d%02d.%03u,%02d%07.4f,%c,%03d%07.4f,%c,1,%02u,0.9,%.1f,M,0.0,M,,",
        utc.tm_hour, utc.tm_min, utc.tm_sec, ms,
        lat_d, lat_m, lat_h,
        lon_d, lon_m, lon_h,
        fix.sv_used_count > 0u ? fix.sv_used_count : 8u,
        fix.altitude_m);
    return append_nmea_cs(body);
}

std::string format_gprmc(const QivGnssFix& fix) {
    const time_t sec = static_cast<time_t>(fix.utc_timestamp_ms / 1000LL);
    const unsigned ms = static_cast<unsigned>(std::max<int64_t>(0, fix.utc_timestamp_ms % 1000LL));
    struct tm utc {};
    gmtime_r(&sec, &utc);

    const double abs_lat = std::abs(fix.latitude_deg);
    const int lat_d = static_cast<int>(abs_lat);
    const double lat_m = (abs_lat - static_cast<double>(lat_d)) * 60.0;
    const char lat_h = (fix.latitude_deg >= 0.0) ? 'N' : 'S';

    const double abs_lon = std::abs(fix.longitude_deg);
    const int lon_d = static_cast<int>(abs_lon);
    const double lon_m = (abs_lon - static_cast<double>(lon_d)) * 60.0;
    const char lon_h = (fix.longitude_deg >= 0.0) ? 'E' : 'W';

    const double knots = static_cast<double>(fix.speed_mps) * 1.9438444924406;
    char body[160]{};
    std::snprintf(
        body, sizeof(body),
        "GPRMC,%02d%02d%02d.%03u,A,%02d%07.4f,%c,%03d%07.4f,%c,%.2f,%.1f,%02d%02d%02d,,,A",
        utc.tm_hour, utc.tm_min, utc.tm_sec, ms,
        lat_d, lat_m, lat_h,
        lon_d, lon_m, lon_h,
        knots, static_cast<double>(fix.bearing_deg),
        utc.tm_mday, utc.tm_mon + 1, (utc.tm_year + 1900) % 100);
    return append_nmea_cs(body);
}

std::vector<IGnssCallback::GnssSvInfo> build_synthetic_svs(uint32_t count) {
    const uint32_t n = std::clamp(count == 0u ? 8u : count, 1u, 12u);
    std::vector<IGnssCallback::GnssSvInfo> list;
    list.reserve(n);
    for (uint32_t i = 0u; i < n; ++i) {
        IGnssCallback::GnssSvInfo sv{};
        const bool is_gps = (i < 6u);
        sv.constellation = is_gps ? GnssConstellationType::GPS : GnssConstellationType::GLONASS;
        sv.svid = is_gps ? static_cast<int32_t>(i + 3u) : static_cast<int32_t>(i - 5u);
        sv.cN0Dbhz = 34.0f + static_cast<float>(i % 5u) * 2.2f;
        sv.basebandCN0DbHz = sv.cN0Dbhz - 2.0f;
        sv.elevationDegrees = 25.0f + static_cast<float>(i * 7u);
        sv.azimuthDegrees = static_cast<float>((i * 45u) % 360u);
        sv.carrierFrequencyHz = is_gps ? 1575420000LL : 1602000000LL;
        sv.svFlag = static_cast<int32_t>(IGnssCallback::GnssSvFlags::HAS_EPHEMERIS_DATA) |
                    static_cast<int32_t>(IGnssCallback::GnssSvFlags::HAS_ALMANAC_DATA) |
                    static_cast<int32_t>(IGnssCallback::GnssSvFlags::USED_IN_FIX) |
                    static_cast<int32_t>(IGnssCallback::GnssSvFlags::HAS_CARRIER_FREQUENCY);
        list.push_back(sv);
    }
    return list;
}

GnssLocation convert_fix(const QivGnssFix& fix) {
    GnssLocation loc{};
    int32_t flags = 0;
    if ((fix.flags & QIV_GNSS_FIX_HAS_LAT_LONG) != 0u) {
        flags |= GnssLocation::HAS_LAT_LONG;
        loc.latitudeDegrees = fix.latitude_deg;
        loc.longitudeDegrees = fix.longitude_deg;
    }
    if ((fix.flags & QIV_GNSS_FIX_HAS_ALTITUDE) != 0u) {
        flags |= GnssLocation::HAS_ALTITUDE;
        loc.altitudeMeters = fix.altitude_m;
    }
    if ((fix.flags & QIV_GNSS_FIX_HAS_SPEED) != 0u) {
        flags |= GnssLocation::HAS_SPEED;
        loc.speedMetersPerSec = fix.speed_mps;
    }
    if ((fix.flags & QIV_GNSS_FIX_HAS_BEARING) != 0u) {
        flags |= GnssLocation::HAS_BEARING;
        loc.bearingDegrees = fix.bearing_deg;
    }
    if ((fix.flags & QIV_GNSS_FIX_HAS_HORIZONTAL_ACCURACY) != 0u) {
        flags |= GnssLocation::HAS_HORIZONTAL_ACCURACY;
        loc.horizontalAccuracyMeters = fix.horizontal_accuracy_m;
    }
    if ((fix.flags & QIV_GNSS_FIX_HAS_VERTICAL_ACCURACY) != 0u) {
        flags |= GnssLocation::HAS_VERTICAL_ACCURACY;
        loc.verticalAccuracyMeters = fix.vertical_accuracy_m;
    }
    if ((fix.flags & QIV_GNSS_FIX_HAS_SPEED_ACCURACY) != 0u) {
        flags |= GnssLocation::HAS_SPEED_ACCURACY;
        loc.speedAccuracyMetersPerSecond = fix.speed_accuracy_mps;
    }
    if ((fix.flags & QIV_GNSS_FIX_HAS_BEARING_ACCURACY) != 0u) {
        flags |= GnssLocation::HAS_BEARING_ACCURACY;
        loc.bearingAccuracyDegrees = fix.bearing_accuracy_deg;
    }
    loc.gnssLocationFlags = flags;
    loc.timestampMillis = (fix.utc_timestamp_ms > 0) ? fix.utc_timestamp_ms : realtime_now_ms();
    loc.elapsedRealtime.flags =
        ElapsedRealtime::HAS_TIMESTAMP_NS | ElapsedRealtime::HAS_TIME_UNCERTAINTY_NS;
    loc.elapsedRealtime.timestampNs = boottime_now_ns();
    loc.elapsedRealtime.timeUncertaintyNs = 1000000.0;
    return loc;
}

} // namespace

QivGnss::QivGnss() = default;

QivGnss::~QivGnss() {
    (void)close();
}

void QivGnss::closeDeviceLocked() noexcept {
    if (dev_fd_ >= 0) {
        (void)ioctl(dev_fd_, QIV_GNSS_IOC_STOP, 0);
        ::close(dev_fd_);
        dev_fd_ = -1;
    }
}

void QivGnss::stopStreamingLocked() noexcept {
    active_ = false;
    if (dev_fd_ >= 0) {
        (void)ioctl(dev_fd_, QIV_GNSS_IOC_STOP, 0);
    }
}

ndk::ScopedAStatus QivGnss::setCallback(const std::shared_ptr<IGnssCallback>& callback) {
    if (callback == nullptr) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }

    // Tear down any previous worker cleanly before installing the new callback.
    {
        std::lock_guard lock(mu_);
        worker_exit_ = true;
        stopStreamingLocked();
    }
    cv_.notify_all();
    if (worker_.joinable()) {
        worker_.join();
    }

    {
        std::lock_guard lock(mu_);
        closeDeviceLocked();
        callback_ = callback;
        worker_exit_ = false;
        active_ = false;
        worker_ = std::thread([this]() { workerLoop(); });
    }

    const int32_t caps = IGnssCallback::CAPABILITY_SCHEDULING |
                         IGnssCallback::CAPABILITY_SINGLE_SHOT;
    (void)callback->gnssSetCapabilitiesCb(caps);

    IGnssCallback::GnssSystemInfo sys_info{};
    sys_info.yearOfHw = 2025;
    sys_info.name = "QivPlayer Virtual GNSS AIDL v7";
    (void)callback->gnssSetSystemInfoCb(sys_info);

    GnssSignalType gps_l1{};
    gps_l1.constellation = GnssConstellationType::GPS;
    gps_l1.carrierFrequencyHz = 1.57542e+09;
    gps_l1.codeType = GnssSignalType::CODE_TYPE_C;

    GnssSignalType glo_l1{};
    glo_l1.constellation = GnssConstellationType::GLONASS;
    glo_l1.carrierFrequencyHz = 1.5980625e+09;
    glo_l1.codeType = GnssSignalType::CODE_TYPE_C;

    (void)callback->gnssSetSignalTypeCapabilitiesCb({gps_l1, glo_l1});
    ALOGI("QivGnss::setCallback registered (0 idle timers until start)");
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus QivGnss::start() {
    std::shared_ptr<IGnssCallback> cb;
    {
        std::lock_guard lock(mu_);
        if (callback_ == nullptr) {
            return ndk::ScopedAStatus::fromServiceSpecificError(ERROR_GENERIC);
        }
        if (dev_fd_ < 0) {
            dev_fd_ = ::open(kQivGnssDevPath, O_RDWR | O_CLOEXEC);
            if (dev_fd_ < 0) {
                ALOGE("open(%s) failed: errno=%d (%s)", kQivGnssDevPath, errno, std::strerror(errno));
                return ndk::ScopedAStatus::fromServiceSpecificError(ERROR_GENERIC);
            }
        }
        QivGnssStartParams params{};
        params.min_interval_ms = min_interval_ms_;
        params.recurrence = recurrence_;
        params.preferred_accuracy_m = preferred_accuracy_m_;
        if (ioctl(dev_fd_, QIV_GNSS_IOC_START, &params) != 0) {
            ALOGE("QIV_GNSS_IOC_START failed: errno=%d (%s)", errno, std::strerror(errno));
            closeDeviceLocked();
            return ndk::ScopedAStatus::fromServiceSpecificError(ERROR_GENERIC);
        }
        active_ = true;
        cb = callback_;
    }
    cv_.notify_all();
    if (cb != nullptr) {
        (void)cb->gnssStatusCb(IGnssCallback::GnssStatusValue::SESSION_BEGIN);
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus QivGnss::stop() {
    std::shared_ptr<IGnssCallback> cb;
    {
        std::lock_guard lock(mu_);
        stopStreamingLocked();
        cb = callback_;
    }
    cv_.notify_all();
    if (cb != nullptr) {
        (void)cb->gnssStatusCb(IGnssCallback::GnssStatusValue::SESSION_END);
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus QivGnss::close() {
    {
        std::lock_guard lock(mu_);
        worker_exit_ = true;
        stopStreamingLocked();
        callback_.reset();
    }
    cv_.notify_all();
    if (worker_.joinable()) {
        worker_.join();
    }
    {
        std::lock_guard lock(mu_);
        closeDeviceLocked();
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus QivGnss::injectTime(int64_t, int64_t, int32_t) {
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus QivGnss::injectLocation(const GnssLocation&) {
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus QivGnss::injectBestLocation(const GnssLocation&) {
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus QivGnss::deleteAidingData(GnssAidingData) {
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus QivGnss::setPositionMode(const PositionModeOptions& options) {
    std::lock_guard lock(mu_);
    const int32_t req = (options.minIntervalMs <= 0) ? static_cast<int32_t>(QIV_GNSS_DEFAULT_INTERVAL_MS)
                                                     : options.minIntervalMs;
    min_interval_ms_ = std::clamp(
        static_cast<uint32_t>(req), QIV_GNSS_MIN_INTERVAL_MS, QIV_GNSS_MAX_INTERVAL_MS);
    recurrence_ = static_cast<uint32_t>(options.recurrence);
    preferred_accuracy_m_ =
        (options.preferredAccuracyMeters > 0) ? static_cast<uint32_t>(options.preferredAccuracyMeters) : 10u;
    if (active_ && dev_fd_ >= 0) {
        QivGnssStartParams params{};
        params.min_interval_ms = min_interval_ms_;
        params.recurrence = recurrence_;
        params.preferred_accuracy_m = preferred_accuracy_m_;
        (void)ioctl(dev_fd_, QIV_GNSS_IOC_START, &params);
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus QivGnss::startSvStatus() {
    std::lock_guard lock(mu_);
    sv_status_active_ = true;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus QivGnss::stopSvStatus() {
    std::lock_guard lock(mu_);
    sv_status_active_ = false;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus QivGnss::startNmea() {
    std::lock_guard lock(mu_);
    nmea_active_ = true;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus QivGnss::stopNmea() {
    std::lock_guard lock(mu_);
    nmea_active_ = false;
    return ndk::ScopedAStatus::ok();
}

void QivGnss::workerLoop() {
    uint32_t last_seq = 0u;
    for (;;) {
        int fd = -1;
        uint32_t wait_timeout_ms = 5000u;
        {
            std::unique_lock lock(mu_);
            cv_.wait(lock, [&]() { return worker_exit_ || active_; });
            if (worker_exit_) {
                break;
            }
            fd = dev_fd_;
            wait_timeout_ms = std::clamp(min_interval_ms_ + 2000u, 1000u, 30000u);
        }

        if (fd < 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            continue;
        }

        QivGnssWaitReq req{};
        req.last_seq = last_seq;
        req.timeout_ms = wait_timeout_ms;
        const int rc = ioctl(fd, QIV_GNSS_IOC_WAIT_FIX, &req);
        if (rc != 0) {
            if (errno == ECANCELED || errno == EINTR || errno == ETIMEDOUT || errno == EAGAIN) {
                continue;
            }
            ALOGW("QIV_GNSS_IOC_WAIT_FIX error: errno=%d (%s)", errno, std::strerror(errno));
            std::lock_guard lock(mu_);
            active_ = false;
            continue;
        }

        last_seq = req.out_fix.fix_seq;
        if ((req.out_fix.flags & QIV_GNSS_FIX_VALID) == 0u) {
            continue;
        }

        std::shared_ptr<IGnssCallback> cb;
        bool emit_sv = false;
        bool emit_nmea = false;
        bool single_shot = false;
        {
            std::lock_guard lock(mu_);
            if (!active_ || worker_exit_) {
                continue;
            }
            cb = callback_;
            emit_sv = sv_status_active_;
            emit_nmea = nmea_active_;
            single_shot = (recurrence_ == static_cast<uint32_t>(GnssPositionRecurrence::RECURRENCE_SINGLE));
            if (single_shot) {
                stopStreamingLocked();
            }
        }

        if (cb != nullptr) {
            const GnssLocation loc = convert_fix(req.out_fix);
            (void)cb->gnssLocationCb(loc);
            if (emit_sv) {
                (void)cb->gnssSvStatusCb(build_synthetic_svs(req.out_fix.sv_used_count));
            }
            if (emit_nmea) {
                (void)cb->gnssNmeaCb(loc.timestampMillis, format_gpgga(req.out_fix));
                (void)cb->gnssNmeaCb(loc.timestampMillis, format_gprmc(req.out_fix));
            }
            if (single_shot) {
                (void)cb->gnssStatusCb(IGnssCallback::GnssStatusValue::SESSION_END);
            }
        }
    }
}

ndk::ScopedAStatus QivGnss::getExtensionPsds(std::shared_ptr<IGnssPsds>* out) {
    *out = nullptr;
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus QivGnss::getExtensionGnssConfiguration(std::shared_ptr<IGnssConfiguration>* out) {
    *out = nullptr;
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus QivGnss::getExtensionGnssPowerIndication(std::shared_ptr<IGnssPowerIndication>* out) {
    *out = nullptr;
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus QivGnss::getExtensionGnssMeasurement(std::shared_ptr<IGnssMeasurementInterface>* out) {
    *out = nullptr;
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus QivGnss::getExtensionGnssBatching(std::shared_ptr<IGnssBatching>* out) {
    *out = nullptr;
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus QivGnss::getExtensionGnssGeofence(std::shared_ptr<IGnssGeofence>* out) {
    *out = nullptr;
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus QivGnss::getExtensionGnssNavigationMessage(
    std::shared_ptr<IGnssNavigationMessageInterface>* out) {
    *out = nullptr;
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus QivGnss::getExtensionAGnss(std::shared_ptr<IAGnss>* out) {
    *out = nullptr;
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus QivGnss::getExtensionAGnssRil(std::shared_ptr<IAGnssRil>* out) {
    *out = nullptr;
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus QivGnss::getExtensionGnssDebug(std::shared_ptr<IGnssDebug>* out) {
    *out = nullptr;
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus QivGnss::getExtensionGnssVisibilityControl(
    std::shared_ptr<visibility_control::IGnssVisibilityControl>* out) {
    *out = nullptr;
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus QivGnss::getExtensionGnssAntennaInfo(std::shared_ptr<IGnssAntennaInfo>* out) {
    *out = nullptr;
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus QivGnss::getExtensionMeasurementCorrections(
    std::shared_ptr<measurement_corrections::IMeasurementCorrectionsInterface>* out) {
    *out = nullptr;
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus QivGnss::getExtensionGnssAssistanceInterface(
    std::shared_ptr<gnss_assistance::IGnssAssistanceInterface>* out) {
    *out = nullptr;
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

} // namespace aidl::android::hardware::gnss::qiv

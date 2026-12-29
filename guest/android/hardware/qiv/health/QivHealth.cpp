// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "QivHealth.hpp"

#include <sys/random.h>
#include <time.h>
#include <unistd.h>

#include <android-base/logging.h>

namespace aidl::android::hardware::health {

int64_t QivHealth::monotonic_boottime_sec() noexcept {
    struct timespec ts {};
    if (clock_gettime(CLOCK_BOOTTIME, &ts) == 0) {
        return static_cast<int64_t>(ts.tv_sec);
    }
    return 0;
}

uint64_t QivHealth::make_boot_seed() noexcept {
    uint64_t seed = 0ULL;
    if (getrandom(&seed, sizeof(seed), GRND_NONBLOCK) == static_cast<ssize_t>(sizeof(seed)) &&
        seed != 0ULL) {
        return seed;
    }
    struct timespec ts {};
    (void)clock_gettime(CLOCK_REALTIME, &ts);
    seed = (static_cast<uint64_t>(ts.tv_sec) << 32) ^ static_cast<uint64_t>(ts.tv_nsec) ^
           (static_cast<uint64_t>(getpid()) * 0x9E3779B97F4A7C15ULL);
    return seed != 0ULL ? seed : 0xA5A55A5A9E3779B9ULL;
}

QivHealth::QivHealth(std::string_view instance_name,
                     std::unique_ptr<struct healthd_config>&& config)
    : Health(instance_name, std::move(config)),
      model_(make_boot_seed(), monotonic_boottime_sec()) {
    const auto boot = sample_locked();
    LOG(INFO) << "QivHealth initialized: level=" << boot.level_pct
              << "% charging=" << (boot.charging ? "true" : "false")
              << " floor=" << boot.discharge_floor_pct << "%"
              << " ceil=" << boot.charge_stop_pct << "%";
}

void QivHealth::OnInit(HalHealthLoop* hal_health_loop, struct healthd_config* config) {
    if (config != nullptr) {
        // Wake at most once per minute (0.0% idle CPU) to publish smooth 1% battery steps.
        config->periodic_chores_interval_fast = 60;
        config->periodic_chores_interval_slow = 60;
    }
    Health::OnInit(hal_health_loop, config);
}

qiv::battery::BatterySnapshot QivHealth::sample_locked() noexcept {
    return model_.sample(monotonic_boottime_sec());
}

void QivHealth::UpdateHealthInfo(HealthInfo* health_info) {
    if (health_info == nullptr) {
        return;
    }
    qiv::battery::BatterySnapshot snap{};
    {
        std::lock_guard<std::mutex> lk(mu_);
        snap = sample_locked();
    }

    health_info->chargerAcOnline = snap.ac_online;
    health_info->chargerUsbOnline = false;
    health_info->chargerWirelessOnline = false;
    health_info->chargerDockOnline = false;
    health_info->maxChargingCurrentMicroamps = snap.ac_online ? 2000000 : 0;
    health_info->maxChargingVoltageMicrovolts = snap.ac_online ? 9000000 : 0;

    health_info->batteryStatus =
            snap.charging ? BatteryStatus::CHARGING : BatteryStatus::DISCHARGING;
    health_info->batteryHealth = BatteryHealth::GOOD;
    health_info->batteryPresent = true;
    health_info->batteryLevel = snap.level_pct;
    health_info->batteryVoltageMillivolts = snap.voltage_mv;
    health_info->batteryTemperatureTenthsCelsius = snap.temperature_tenths_c;
    health_info->batteryCurrentMicroamps = snap.current_ua;
    health_info->batteryCurrentAverageMicroamps = snap.current_avg_ua;
    health_info->batteryCycleCount = snap.cycle_count;
    health_info->batteryFullChargeUah = snap.full_charge_uah;
    health_info->batteryChargeCounterUah = snap.charge_counter_uah;
    health_info->batteryFullChargeDesignCapacityUah = snap.full_charge_uah;
    health_info->batteryTechnology = "Li-ion";
}

ndk::ScopedAStatus QivHealth::getChargeCounterUah(int32_t* out) {
    if (out == nullptr) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_NULL_POINTER);
    }
    std::lock_guard<std::mutex> lk(mu_);
    *out = sample_locked().charge_counter_uah;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus QivHealth::getCurrentNowMicroamps(int32_t* out) {
    if (out == nullptr) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_NULL_POINTER);
    }
    std::lock_guard<std::mutex> lk(mu_);
    *out = sample_locked().current_ua;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus QivHealth::getCurrentAverageMicroamps(int32_t* out) {
    if (out == nullptr) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_NULL_POINTER);
    }
    std::lock_guard<std::mutex> lk(mu_);
    *out = sample_locked().current_avg_ua;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus QivHealth::getCapacity(int32_t* out) {
    if (out == nullptr) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_NULL_POINTER);
    }
    std::lock_guard<std::mutex> lk(mu_);
    *out = sample_locked().level_pct;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus QivHealth::getChargeStatus(BatteryStatus* out) {
    if (out == nullptr) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_NULL_POINTER);
    }
    std::lock_guard<std::mutex> lk(mu_);
    *out = sample_locked().charging ? BatteryStatus::CHARGING : BatteryStatus::DISCHARGING;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus QivHealth::getEnergyCounterNwh(int64_t* out) {
    if (out == nullptr) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_NULL_POINTER);
    }
    std::lock_guard<std::mutex> lk(mu_);
    *out = sample_locked().energy_counter_nwh;
    return ndk::ScopedAStatus::ok();
}

}  // namespace aidl::android::hardware::health

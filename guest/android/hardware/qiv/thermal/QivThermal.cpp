// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#define LOG_TAG "QivThermal"

#include "QivThermal.hpp"

#include <qiv/thermal_power_model.hpp>

#include <algorithm>

namespace qiv::thermal {

namespace {

using aidl::android::hardware::thermal::CoolingDevice;
using aidl::android::hardware::thermal::CoolingType;
using aidl::android::hardware::thermal::ICoolingDeviceChangedCallback;
using aidl::android::hardware::thermal::IThermalChangedCallback;
using aidl::android::hardware::thermal::Temperature;
using aidl::android::hardware::thermal::TemperatureThreshold;
using aidl::android::hardware::thermal::TemperatureType;
using aidl::android::hardware::thermal::ThrottlingSeverity;

bool binders_equal(
    const std::shared_ptr<::ndk::ICInterface>& lhs,
    const std::shared_ptr<::ndk::ICInterface>& rhs) noexcept {
    if (lhs == nullptr || rhs == nullptr || !lhs->isRemote() || !rhs->isRemote()) {
        return lhs == rhs;
    }
    return lhs->asBinder() == rhs->asBinder();
}

std::vector<Temperature> build_temperatures(std::optional<int32_t> filter) {
    const auto readings = qiv::hal::ThermalModel::temperatures(filter);
    std::vector<Temperature> out;
    out.reserve(readings.size());
    for (const auto& r : readings) {
        Temperature t{};
        t.type = static_cast<TemperatureType>(r.type);
        t.name = r.name;
        t.value = r.value_c;
        t.throttlingStatus = static_cast<ThrottlingSeverity>(r.throttling_status);
        out.push_back(std::move(t));
    }
    return out;
}

std::vector<TemperatureThreshold> build_thresholds(std::optional<int32_t> filter) {
    const auto specs = qiv::hal::ThermalModel::thresholds(filter);
    std::vector<TemperatureThreshold> out;
    out.reserve(specs.size());
    for (const auto& s : specs) {
        TemperatureThreshold th{};
        th.type = static_cast<TemperatureType>(s.type);
        th.name = s.name;
        th.hotThrottlingThresholds.assign(s.hot_c.begin(), s.hot_c.end());
        th.coldThrottlingThresholds.assign(s.cold_c.begin(), s.cold_c.end());
        out.push_back(std::move(th));
    }
    return out;
}

} // namespace

ndk::ScopedAStatus QivThermal::getCoolingDevices(std::vector<CoolingDevice>* out_devices) {
    if (out_devices == nullptr) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    out_devices->clear();
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus QivThermal::getCoolingDevicesWithType(
    CoolingType,
    std::vector<CoolingDevice>* out_devices) {
    return getCoolingDevices(out_devices);
}

ndk::ScopedAStatus QivThermal::getTemperatures(std::vector<Temperature>* out_temperatures) {
    if (out_temperatures == nullptr) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    *out_temperatures = build_temperatures(std::nullopt);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus QivThermal::getTemperaturesWithType(
    TemperatureType in_type,
    std::vector<Temperature>* out_temperatures) {
    if (out_temperatures == nullptr) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    *out_temperatures = build_temperatures(static_cast<int32_t>(in_type));
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus QivThermal::getTemperatureThresholds(
    std::vector<TemperatureThreshold>* out_thresholds) {
    if (out_thresholds == nullptr) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    *out_thresholds = build_thresholds(std::nullopt);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus QivThermal::getTemperatureThresholdsWithType(
    TemperatureType in_type,
    std::vector<TemperatureThreshold>* out_thresholds) {
    if (out_thresholds == nullptr) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    *out_thresholds = build_thresholds(static_cast<int32_t>(in_type));
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus QivThermal::register_thermal_cb(
    const std::shared_ptr<IThermalChangedCallback>& in_callback,
    std::optional<TemperatureType> filter) {
    if (in_callback == nullptr) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    {
        std::lock_guard lock(mu_);
        const bool exists = std::any_of(
            thermal_cbs_.begin(), thermal_cbs_.end(),
            [&](const ThermalCbEntry& e) { return binders_equal(e.cb, in_callback); });
        if (exists) {
            return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
        }
        if (thermal_cbs_.size() >= kMaxCallbacks) {
            return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
        }
        thermal_cbs_.push_back(ThermalCbEntry{in_callback, filter});
    }
    // Deliver one initial nominal snapshot so ThermalManagerService observes NONE immediately
    // without requiring any background polling thread.
    const auto initial = build_temperatures(
        filter.has_value() ? std::optional<int32_t>(static_cast<int32_t>(*filter)) : std::nullopt);
    for (const auto& t : initial) {
        (void)in_callback->notifyThrottling(t);
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus QivThermal::registerThermalChangedCallback(
    const std::shared_ptr<IThermalChangedCallback>& in_callback) {
    return register_thermal_cb(in_callback, std::nullopt);
}

ndk::ScopedAStatus QivThermal::registerThermalChangedCallbackWithType(
    const std::shared_ptr<IThermalChangedCallback>& in_callback,
    TemperatureType in_type) {
    return register_thermal_cb(in_callback, in_type);
}

ndk::ScopedAStatus QivThermal::unregisterThermalChangedCallback(
    const std::shared_ptr<IThermalChangedCallback>& in_callback) {
    if (in_callback == nullptr) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    std::lock_guard lock(mu_);
    const auto prev = thermal_cbs_.size();
    thermal_cbs_.erase(
        std::remove_if(
            thermal_cbs_.begin(), thermal_cbs_.end(),
            [&](const ThermalCbEntry& e) { return binders_equal(e.cb, in_callback); }),
        thermal_cbs_.end());
    if (thermal_cbs_.size() == prev) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus QivThermal::registerCoolingDeviceChangedCallbackWithType(
    const std::shared_ptr<ICoolingDeviceChangedCallback>& in_callback,
    CoolingType in_type) {
    if (in_callback == nullptr) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    std::lock_guard lock(mu_);
    const bool exists = std::any_of(
        cooling_cbs_.begin(), cooling_cbs_.end(),
        [&](const CoolingCbEntry& e) { return binders_equal(e.cb, in_callback); });
    if (exists) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    if (cooling_cbs_.size() >= kMaxCallbacks) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    cooling_cbs_.push_back(CoolingCbEntry{in_callback, in_type});
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus QivThermal::unregisterCoolingDeviceChangedCallback(
    const std::shared_ptr<ICoolingDeviceChangedCallback>& in_callback) {
    if (in_callback == nullptr) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    std::lock_guard lock(mu_);
    const auto prev = cooling_cbs_.size();
    cooling_cbs_.erase(
        std::remove_if(
            cooling_cbs_.begin(), cooling_cbs_.end(),
            [&](const CoolingCbEntry& e) { return binders_equal(e.cb, in_callback); }),
        cooling_cbs_.end());
    if (cooling_cbs_.size() == prev) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus QivThermal::forecastSkinTemperature(
    int32_t forecastSeconds,
    float* _aidl_return) {
    if (_aidl_return == nullptr) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    *_aidl_return = qiv::hal::ThermalModel::forecast_skin_temperature_c(forecastSeconds);
    return ndk::ScopedAStatus::ok();
}

} // namespace qiv::thermal

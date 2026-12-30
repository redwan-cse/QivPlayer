// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <qiv/thermal_power_model.hpp>

#include <aidl/android/hardware/thermal/BnThermal.h>
#include <android/binder_auto_utils.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

namespace qiv::thermal {

class QivThermal final : public aidl::android::hardware::thermal::BnThermal {
public:
    static constexpr size_t kMaxCallbacks = 64u;

    QivThermal();
    ~QivThermal() override;

    ndk::ScopedAStatus getCoolingDevices(
        std::vector<aidl::android::hardware::thermal::CoolingDevice>* out_devices) override;
    ndk::ScopedAStatus getCoolingDevicesWithType(
        aidl::android::hardware::thermal::CoolingType in_type,
        std::vector<aidl::android::hardware::thermal::CoolingDevice>* out_devices) override;

    ndk::ScopedAStatus getTemperatures(
        std::vector<aidl::android::hardware::thermal::Temperature>* out_temperatures) override;
    ndk::ScopedAStatus getTemperaturesWithType(
        aidl::android::hardware::thermal::TemperatureType in_type,
        std::vector<aidl::android::hardware::thermal::Temperature>* out_temperatures) override;

    ndk::ScopedAStatus getTemperatureThresholds(
        std::vector<aidl::android::hardware::thermal::TemperatureThreshold>* out_thresholds) override;
    ndk::ScopedAStatus getTemperatureThresholdsWithType(
        aidl::android::hardware::thermal::TemperatureType in_type,
        std::vector<aidl::android::hardware::thermal::TemperatureThreshold>* out_thresholds) override;

    ndk::ScopedAStatus registerThermalChangedCallback(
        const std::shared_ptr<aidl::android::hardware::thermal::IThermalChangedCallback>& in_callback) override;
    ndk::ScopedAStatus registerThermalChangedCallbackWithType(
        const std::shared_ptr<aidl::android::hardware::thermal::IThermalChangedCallback>& in_callback,
        aidl::android::hardware::thermal::TemperatureType in_type) override;
    ndk::ScopedAStatus unregisterThermalChangedCallback(
        const std::shared_ptr<aidl::android::hardware::thermal::IThermalChangedCallback>& in_callback) override;

    ndk::ScopedAStatus registerCoolingDeviceChangedCallbackWithType(
        const std::shared_ptr<aidl::android::hardware::thermal::ICoolingDeviceChangedCallback>& in_callback,
        aidl::android::hardware::thermal::CoolingType in_type) override;
    ndk::ScopedAStatus unregisterCoolingDeviceChangedCallback(
        const std::shared_ptr<aidl::android::hardware::thermal::ICoolingDeviceChangedCallback>& in_callback) override;

    ndk::ScopedAStatus forecastSkinTemperature(
        int32_t forecastSeconds,
        float* _aidl_return) override;

private:
    struct SharedThermalState;

    struct DeathCookie {
        std::weak_ptr<SharedThermalState> state;
        uint64_t token = 0ULL;
        bool is_cooling = false;
    };

    struct ThermalCbEntry {
        std::shared_ptr<aidl::android::hardware::thermal::IThermalChangedCallback> cb;
        std::optional<aidl::android::hardware::thermal::TemperatureType> filter;
        DeathCookie* death_cookie = nullptr;
    };

    struct CoolingCbEntry {
        std::shared_ptr<aidl::android::hardware::thermal::ICoolingDeviceChangedCallback> cb;
        aidl::android::hardware::thermal::CoolingType filter;
        DeathCookie* death_cookie = nullptr;
    };

    struct SharedThermalState {
        std::mutex mu;
        qiv::hal::BoundedCallbackRegistry<ThermalCbEntry, kMaxCallbacks> thermal_cbs;
        qiv::hal::BoundedCallbackRegistry<CoolingCbEntry, kMaxCallbacks> cooling_cbs;
    };

    static void on_binder_died(void* cookie);
    static void on_binder_unlinked(void* cookie);

    ndk::ScopedAStatus register_thermal_cb(
        const std::shared_ptr<aidl::android::hardware::thermal::IThermalChangedCallback>& in_callback,
        std::optional<aidl::android::hardware::thermal::TemperatureType> filter);

    std::shared_ptr<SharedThermalState> state_;
    ndk::ScopedAIBinder_DeathRecipient death_recipient_;
};

} // namespace qiv::thermal

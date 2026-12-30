// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#define LOG_TAG "QivThermal"

#include "QivThermal.hpp"

#include <android/binder_ibinder.h>

#include <cstdint>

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

[[nodiscard]] uint64_t binder_token_for(const std::shared_ptr<::ndk::ICInterface>& cb) noexcept {
    if (cb == nullptr) {
        return 0ULL;
    }
    if (cb->isRemote()) {
        return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(cb->asBinder().get()));
    }
    return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(cb.get()));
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

QivThermal::QivThermal()
    : state_(std::make_shared<SharedThermalState>()),
      death_recipient_(AIBinder_DeathRecipient_new(&QivThermal::on_binder_died)) {
    if (death_recipient_.get() != nullptr) {
        AIBinder_DeathRecipient_setOnUnlinked(
            death_recipient_.get(), &QivThermal::on_binder_unlinked);
    }
}

QivThermal::~QivThermal() {
    // Reset death_recipient_ before state_ releases so libbinder_ndk unlinks all remaining
    // remote binders cleanly and fires on_binder_unlinked for every allocated DeathCookie.
    death_recipient_.set(nullptr);
}

void QivThermal::on_binder_died(void* raw_cookie) {
    auto* cookie = static_cast<DeathCookie*>(raw_cookie);
    if (cookie == nullptr) {
        return;
    }
    if (auto st = cookie->state.lock()) {
        std::lock_guard lock(st->mu);
        if (cookie->is_cooling) {
            (void)st->cooling_cbs.prune_dead_token(cookie->token);
        } else {
            (void)st->thermal_cbs.prune_dead_token(cookie->token);
        }
    }
}

void QivThermal::on_binder_unlinked(void* raw_cookie) {
    delete static_cast<DeathCookie*>(raw_cookie);
}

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
    const uint64_t token = binder_token_for(in_callback);
    const bool is_remote = in_callback->isRemote();
    if (is_remote && death_recipient_.get() == nullptr) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }

    DeathCookie* cookie = nullptr;
    {
        std::lock_guard lock(state_->mu);
        if (is_remote) {
            cookie = new DeathCookie{state_, token, false};
        }
        using RegRes = qiv::hal::BoundedCallbackRegistry<ThermalCbEntry, kMaxCallbacks>::RegisterResult;
        const RegRes res = state_->thermal_cbs.register_entry(
            token, ThermalCbEntry{in_callback, filter, cookie});
        if (res != RegRes::Ok) {
            delete cookie;
            return ndk::ScopedAStatus::fromExceptionCode(
                res == RegRes::Duplicate ? EX_ILLEGAL_ARGUMENT : EX_ILLEGAL_STATE);
        }
    }

    if (is_remote) {
        // Per libbinder_ndk (API 33+), on_binder_unlinked is guaranteed to delete cookie
        // once AIBinder_linkToDeath is invoked — even when linkToDeath returns an error.
        const binder_status_t st = AIBinder_linkToDeath(
            in_callback->asBinder().get(), death_recipient_.get(), cookie);
        if (st != STATUS_OK) {
            std::lock_guard lock(state_->mu);
            (void)state_->thermal_cbs.unregister_token(token);
            return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
        }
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
    const uint64_t token = binder_token_for(in_callback);
    std::optional<ThermalCbEntry> removed;
    {
        std::lock_guard lock(state_->mu);
        removed = state_->thermal_cbs.take_entry(token);
    }
    if (!removed.has_value()) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    if (removed->death_cookie != nullptr && death_recipient_.get() != nullptr &&
        removed->cb != nullptr && removed->cb->isRemote()) {
        (void)AIBinder_unlinkToDeath(
            removed->cb->asBinder().get(), death_recipient_.get(), removed->death_cookie);
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus QivThermal::registerCoolingDeviceChangedCallbackWithType(
    const std::shared_ptr<ICoolingDeviceChangedCallback>& in_callback,
    CoolingType in_type) {
    if (in_callback == nullptr) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    const uint64_t token = binder_token_for(in_callback);
    const bool is_remote = in_callback->isRemote();
    if (is_remote && death_recipient_.get() == nullptr) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }

    DeathCookie* cookie = nullptr;
    {
        std::lock_guard lock(state_->mu);
        if (is_remote) {
            cookie = new DeathCookie{state_, token, true};
        }
        using RegRes = qiv::hal::BoundedCallbackRegistry<CoolingCbEntry, kMaxCallbacks>::RegisterResult;
        const RegRes res = state_->cooling_cbs.register_entry(
            token, CoolingCbEntry{in_callback, in_type, cookie});
        if (res != RegRes::Ok) {
            delete cookie;
            return ndk::ScopedAStatus::fromExceptionCode(
                res == RegRes::Duplicate ? EX_ILLEGAL_ARGUMENT : EX_ILLEGAL_STATE);
        }
    }

    if (is_remote) {
        const binder_status_t st = AIBinder_linkToDeath(
            in_callback->asBinder().get(), death_recipient_.get(), cookie);
        if (st != STATUS_OK) {
            std::lock_guard lock(state_->mu);
            (void)state_->cooling_cbs.unregister_token(token);
            return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
        }
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus QivThermal::unregisterCoolingDeviceChangedCallback(
    const std::shared_ptr<ICoolingDeviceChangedCallback>& in_callback) {
    if (in_callback == nullptr) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    const uint64_t token = binder_token_for(in_callback);
    std::optional<CoolingCbEntry> removed;
    {
        std::lock_guard lock(state_->mu);
        removed = state_->cooling_cbs.take_entry(token);
    }
    if (!removed.has_value()) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    if (removed->death_cookie != nullptr && death_recipient_.get() != nullptr &&
        removed->cb != nullptr && removed->cb->isRemote()) {
        (void)AIBinder_unlinkToDeath(
            removed->cb->asBinder().get(), death_recipient_.get(), removed->death_cookie);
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

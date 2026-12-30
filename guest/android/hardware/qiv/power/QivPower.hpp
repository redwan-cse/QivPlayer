// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <qiv/thermal_power_model.hpp>

#include <aidl/android/hardware/power/BnPower.h>
#include <aidl/android/hardware/power/BnPowerHintSession.h>

#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

namespace qiv::power {

struct SharedPowerState {
    std::mutex mu;
    qiv::hal::PowerSessionTracker tracker;
};

class QivPowerHintSession final : public aidl::android::hardware::power::BnPowerHintSession {
public:
    QivPowerHintSession(std::shared_ptr<SharedPowerState> state, uint64_t session_id) noexcept;
    ~QivPowerHintSession() override;

    ndk::ScopedAStatus updateTargetWorkDuration(int64_t targetDurationNanos) override;
    ndk::ScopedAStatus reportActualWorkDuration(
        const std::vector<aidl::android::hardware::power::WorkDuration>& durations) override;
    ndk::ScopedAStatus pause() override;
    ndk::ScopedAStatus resume() override;
    ndk::ScopedAStatus close() override;
    ndk::ScopedAStatus sendHint(aidl::android::hardware::power::SessionHint hint) override;
    ndk::ScopedAStatus setThreads(const std::vector<int32_t>& threadIds) override;
    ndk::ScopedAStatus setMode(
        aidl::android::hardware::power::SessionMode mode, bool enabled) override;
    ndk::ScopedAStatus getSessionConfig(
        aidl::android::hardware::power::SessionConfig* _aidl_return) override;

private:
    void release_slot() noexcept;

    std::shared_ptr<SharedPowerState> state_;
    uint64_t session_id_ = 0ULL;
    std::mutex session_mu_;
    bool closed_ = false;
};

class QivPower final : public aidl::android::hardware::power::BnPower {
public:
    QivPower();

    ndk::ScopedAStatus setMode(
        aidl::android::hardware::power::Mode type, bool enabled) override;
    ndk::ScopedAStatus isModeSupported(
        aidl::android::hardware::power::Mode type, bool* _aidl_return) override;
    ndk::ScopedAStatus setBoost(
        aidl::android::hardware::power::Boost type, int32_t durationMs) override;
    ndk::ScopedAStatus isBoostSupported(
        aidl::android::hardware::power::Boost type, bool* _aidl_return) override;
    ndk::ScopedAStatus createHintSession(
        int32_t tgid,
        int32_t uid,
        const std::vector<int32_t>& threadIds,
        int64_t durationNanos,
        std::shared_ptr<aidl::android::hardware::power::IPowerHintSession>* _aidl_return) override;
    ndk::ScopedAStatus createHintSessionWithConfig(
        int32_t tgid,
        int32_t uid,
        const std::vector<int32_t>& threadIds,
        int64_t durationNanos,
        aidl::android::hardware::power::SessionTag tag,
        aidl::android::hardware::power::SessionConfig* config,
        std::shared_ptr<aidl::android::hardware::power::IPowerHintSession>* _aidl_return) override;
    ndk::ScopedAStatus getHintSessionPreferredRate(int64_t* outNanoseconds) override;
    ndk::ScopedAStatus getSessionChannel(
        int32_t tgid,
        int32_t uid,
        aidl::android::hardware::power::ChannelConfig* _aidl_return) override;
    ndk::ScopedAStatus closeSessionChannel(int32_t tgid, int32_t uid) override;
    ndk::ScopedAStatus getSupportInfo(
        aidl::android::hardware::power::SupportInfo* _aidl_return) override;
    ndk::ScopedAStatus getCpuHeadroom(
        const aidl::android::hardware::power::CpuHeadroomParams& params,
        aidl::android::hardware::power::CpuHeadroomResult* _aidl_return) override;
    ndk::ScopedAStatus getGpuHeadroom(
        const aidl::android::hardware::power::GpuHeadroomParams& params,
        aidl::android::hardware::power::GpuHeadroomResult* _aidl_return) override;
    ndk::ScopedAStatus sendCompositionData(
        const std::vector<aidl::android::hardware::power::CompositionData>& in_data) override;
    ndk::ScopedAStatus sendCompositionUpdate(
        const aidl::android::hardware::power::CompositionUpdate& in_update) override;

private:
    std::shared_ptr<SharedPowerState> state_;
};

} // namespace qiv::power

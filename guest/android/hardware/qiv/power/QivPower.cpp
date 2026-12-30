// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#define LOG_TAG "QivPower"

#include "QivPower.hpp"

#include <utility>

namespace qiv::power {

namespace {

using aidl::android::hardware::power::Boost;
using aidl::android::hardware::power::ChannelConfig;
using aidl::android::hardware::power::CompositionData;
using aidl::android::hardware::power::CompositionUpdate;
using aidl::android::hardware::power::CpuHeadroomParams;
using aidl::android::hardware::power::CpuHeadroomResult;
using aidl::android::hardware::power::GpuHeadroomParams;
using aidl::android::hardware::power::GpuHeadroomResult;
using aidl::android::hardware::power::IPowerHintSession;
using aidl::android::hardware::power::Mode;
using aidl::android::hardware::power::SessionConfig;
using aidl::android::hardware::power::SessionHint;
using aidl::android::hardware::power::SessionMode;
using aidl::android::hardware::power::SessionTag;
using aidl::android::hardware::power::SupportInfo;
using aidl::android::hardware::power::WorkDuration;

template <typename E>
constexpr int64_t enum_bit(E val) noexcept {
    const auto idx = static_cast<uint32_t>(val);
    return (idx < 63u) ? (int64_t{1} << idx) : 0LL;
}

constexpr int64_t kSupportedModesMask =
    enum_bit(Mode::LOW_POWER) |
    enum_bit(Mode::SUSTAINED_PERFORMANCE) |
    enum_bit(Mode::LAUNCH) |
    enum_bit(Mode::INTERACTIVE) |
    enum_bit(Mode::FIXED_PERFORMANCE) |
    enum_bit(Mode::EXPENSIVE_RENDERING) |
    enum_bit(Mode::DISPLAY_INACTIVE) |
    enum_bit(Mode::GAME) |
    enum_bit(Mode::GAME_LOADING);

constexpr int64_t kSupportedBoostsMask =
    enum_bit(Boost::INTERACTION) |
    enum_bit(Boost::DISPLAY_UPDATE_IMMINENT) |
    enum_bit(Boost::AUDIO_LAUNCH) |
    enum_bit(Boost::CAMERA_LAUNCH) |
    enum_bit(Boost::CAMERA_SHOT);

constexpr int64_t kSupportedSessionHintsMask =
    enum_bit(SessionHint::CPU_LOAD_UP) |
    enum_bit(SessionHint::CPU_LOAD_DOWN) |
    enum_bit(SessionHint::CPU_LOAD_RESET) |
    enum_bit(SessionHint::CPU_LOAD_RESUME) |
    enum_bit(SessionHint::POWER_EFFICIENCY) |
    enum_bit(SessionHint::GPU_LOAD_UP) |
    enum_bit(SessionHint::GPU_LOAD_DOWN) |
    enum_bit(SessionHint::GPU_LOAD_RESET);

constexpr int64_t kSupportedSessionModesMask =
    enum_bit(SessionMode::POWER_EFFICIENCY);

constexpr int64_t kSupportedSessionTagsMask =
    enum_bit(SessionTag::OTHER) |
    enum_bit(SessionTag::SURFACEFLINGER) |
    enum_bit(SessionTag::HWUI) |
    enum_bit(SessionTag::GAME) |
    enum_bit(SessionTag::APP);

bool is_mode_in_mask(Mode type) noexcept {
    const int64_t bit = enum_bit(type);
    return bit != 0LL && (kSupportedModesMask & bit) != 0LL;
}

bool is_boost_in_mask(Boost type) noexcept {
    const int64_t bit = enum_bit(type);
    return bit != 0LL && (kSupportedBoostsMask & bit) != 0LL;
}

} // namespace

QivPowerHintSession::QivPowerHintSession(
    std::shared_ptr<SharedPowerState> state,
    uint64_t session_id) noexcept
    : state_(std::move(state)), session_id_(session_id) {}

QivPowerHintSession::~QivPowerHintSession() {
    release_slot();
}

void QivPowerHintSession::release_slot() noexcept {
    bool should_close = false;
    {
        std::lock_guard lock(session_mu_);
        if (!closed_) {
            closed_ = true;
            should_close = true;
        }
    }
    if (should_close && state_ != nullptr) {
        std::lock_guard state_lock(state_->mu);
        (void)state_->tracker.close_session(session_id_);
    }
}

ndk::ScopedAStatus QivPowerHintSession::updateTargetWorkDuration(int64_t targetDurationNanos) {
    std::lock_guard lock(session_mu_);
    if (closed_ || state_ == nullptr) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    std::lock_guard state_lock(state_->mu);
    if (!state_->tracker.update_target(session_id_, targetDurationNanos)) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus QivPowerHintSession::reportActualWorkDuration(
    const std::vector<WorkDuration>& durations) {
    std::lock_guard lock(session_mu_);
    if (closed_) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    if (durations.empty()) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus QivPowerHintSession::pause() {
    std::lock_guard lock(session_mu_);
    if (closed_ || state_ == nullptr) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    std::lock_guard state_lock(state_->mu);
    (void)state_->tracker.set_paused(session_id_, true);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus QivPowerHintSession::resume() {
    std::lock_guard lock(session_mu_);
    if (closed_ || state_ == nullptr) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    std::lock_guard state_lock(state_->mu);
    (void)state_->tracker.set_paused(session_id_, false);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus QivPowerHintSession::close() {
    release_slot();
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus QivPowerHintSession::sendHint(SessionHint) {
    std::lock_guard lock(session_mu_);
    if (closed_) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus QivPowerHintSession::setThreads(const std::vector<int32_t>& threadIds) {
    std::lock_guard lock(session_mu_);
    if (closed_ || state_ == nullptr) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    std::lock_guard state_lock(state_->mu);
    if (!state_->tracker.update_threads(session_id_, threadIds)) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus QivPowerHintSession::setMode(SessionMode, bool) {
    std::lock_guard lock(session_mu_);
    if (closed_) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus QivPowerHintSession::getSessionConfig(SessionConfig* _aidl_return) {
    if (_aidl_return == nullptr) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    _aidl_return->id = static_cast<int64_t>(session_id_);
    return ndk::ScopedAStatus::ok();
}

QivPower::QivPower() : state_(std::make_shared<SharedPowerState>()) {}

ndk::ScopedAStatus QivPower::setMode(Mode type, bool enabled) {
    if (!is_mode_in_mask(type)) {
        return ndk::ScopedAStatus::ok();
    }
    std::lock_guard lock(state_->mu);
    (void)state_->tracker.set_mode(static_cast<uint32_t>(type), enabled);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus QivPower::isModeSupported(Mode type, bool* _aidl_return) {
    if (_aidl_return == nullptr) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    *_aidl_return = is_mode_in_mask(type);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus QivPower::setBoost(Boost, int32_t) {
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus QivPower::isBoostSupported(Boost type, bool* _aidl_return) {
    if (_aidl_return == nullptr) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    *_aidl_return = is_boost_in_mask(type);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus QivPower::createHintSession(
    int32_t tgid,
    int32_t uid,
    const std::vector<int32_t>& threadIds,
    int64_t durationNanos,
    std::shared_ptr<IPowerHintSession>* _aidl_return) {
    if (_aidl_return == nullptr) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    *_aidl_return = nullptr;
    if (threadIds.empty() || threadIds.size() > qiv::hal::PowerSessionTracker::kMaxTidsPerSession ||
        durationNanos <= 0LL || durationNanos > qiv::hal::PowerSessionTracker::kMaxTargetDurationNs) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }

    std::optional<uint64_t> sid;
    {
        std::lock_guard lock(state_->mu);
        sid = state_->tracker.create_session(tgid, uid, threadIds, durationNanos);
    }
    if (!sid.has_value()) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    *_aidl_return = ndk::SharedRefBase::make<QivPowerHintSession>(state_, *sid);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus QivPower::createHintSessionWithConfig(
    int32_t tgid,
    int32_t uid,
    const std::vector<int32_t>& threadIds,
    int64_t durationNanos,
    SessionTag,
    SessionConfig* config,
    std::shared_ptr<IPowerHintSession>* _aidl_return) {
    auto status = createHintSession(tgid, uid, threadIds, durationNanos, _aidl_return);
    if (!status.isOk() || _aidl_return == nullptr || *_aidl_return == nullptr) {
        return status;
    }
    if (config != nullptr) {
        (void)(*_aidl_return)->getSessionConfig(config);
    }
    return status;
}

ndk::ScopedAStatus QivPower::getHintSessionPreferredRate(int64_t* outNanoseconds) {
    if (outNanoseconds == nullptr) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    *outNanoseconds = 8'333'333LL; // 120 Hz ADPF preferred rate
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus QivPower::getSessionChannel(int32_t, int32_t, ChannelConfig*) {
    // Intentionally unsupported so zero stray background FMQ polling threads spawn.
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus QivPower::closeSessionChannel(int32_t, int32_t) {
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus QivPower::getSupportInfo(SupportInfo* _aidl_return) {
    if (_aidl_return == nullptr) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    SupportInfo info{};
    info.usesSessions = true;
    info.modes = kSupportedModesMask;
    info.boosts = kSupportedBoostsMask;
    info.sessionHints = kSupportedSessionHintsMask;
    info.sessionModes = kSupportedSessionModesMask;
    info.sessionTags = kSupportedSessionTagsMask;
    info.compositionData.isSupported = false;
    info.compositionData.disableGpuFences = false;
    info.compositionData.maxBatchSize = 1;
    info.compositionData.alwaysBatch = false;
    info.headroom.isCpuSupported = false;
    info.headroom.isGpuSupported = false;
    info.headroom.cpuMinIntervalMillis = 0;
    info.headroom.gpuMinIntervalMillis = 0;
    *_aidl_return = info;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus QivPower::getCpuHeadroom(const CpuHeadroomParams&, CpuHeadroomResult*) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus QivPower::getGpuHeadroom(const GpuHeadroomParams&, GpuHeadroomResult*) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus QivPower::sendCompositionData(const std::vector<CompositionData>&) {
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus QivPower::sendCompositionUpdate(const CompositionUpdate&) {
    return ndk::ScopedAStatus::ok();
}

} // namespace qiv::power

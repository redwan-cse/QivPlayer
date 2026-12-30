// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <unordered_map>
#include <vector>

namespace qiv::hal {

// Matches android.hardware.thermal.TemperatureType (AIDL V3).
enum class ThermalSensorType : int32_t {
    Cpu = 0,
    Gpu = 1,
    Battery = 2,
    Skin = 3,
    PowerAmplifier = 5,
};

struct ThermalSensorReading {
    int32_t type = 0;
    const char* name = "";
    float value_c = 0.0f;
    int32_t throttling_status = 0; // ThrottlingSeverity::NONE
};

struct ThermalThresholdSpec {
    int32_t type = 0;
    const char* name = "";
    std::array<float, 7> hot_c{};
    std::array<float, 7> cold_c{};
};

// Pure, zero-idle thermal model reporting nominal cool virtual temperatures and
// monotonic thresholds so Android ThermalManagerService computes finite positive headroom
// without spawning background polling timers.
class ThermalModel {
public:
    static constexpr float kNominalCpuC = 34.0f;
    static constexpr float kNominalGpuC = 35.0f;
    static constexpr float kNominalBatteryC = 30.0f;
    static constexpr float kNominalSkinC = 32.0f;
    static constexpr float kNominalPowerAmpC = 31.0f;

    [[nodiscard]] static std::vector<ThermalSensorReading> temperatures(
        std::optional<int32_t> filter_type = std::nullopt) {
        static constexpr std::array<ThermalSensorReading, 5> kSensors = {{
            {static_cast<int32_t>(ThermalSensorType::Cpu), "qiv-cpu", kNominalCpuC, 0},
            {static_cast<int32_t>(ThermalSensorType::Gpu), "qiv-gpu", kNominalGpuC, 0},
            {static_cast<int32_t>(ThermalSensorType::Battery), "qiv-battery", kNominalBatteryC, 0},
            {static_cast<int32_t>(ThermalSensorType::Skin), "qiv-skin", kNominalSkinC, 0},
            {static_cast<int32_t>(ThermalSensorType::PowerAmplifier), "qiv-pa", kNominalPowerAmpC, 0},
        }};
        std::vector<ThermalSensorReading> out;
        out.reserve(filter_type.has_value() ? 1u : kSensors.size());
        for (const auto& s : kSensors) {
            if (!filter_type.has_value() || s.type == *filter_type) {
                out.push_back(s);
            }
        }
        return out;
    }

    [[nodiscard]] static std::vector<ThermalThresholdSpec> thresholds(
        std::optional<int32_t> filter_type = std::nullopt) {
        constexpr float kNan = std::numeric_limits<float>::quiet_NaN();
        constexpr std::array<float, 7> kColdNone = {kNan, kNan, kNan, kNan, kNan, kNan, kNan};
        // ThrottlingSeverity indices: 0=NONE, 1=LIGHT, 2=MODERATE, 3=SEVERE, 4=CRITICAL, 5=EMERGENCY, 6=SHUTDOWN
        constexpr std::array<float, 7> kSkinHot = {kNan, 43.0f, 47.0f, 51.0f, 55.0f, 60.0f, 65.0f};
        constexpr std::array<float, 7> kSiliconHot = {kNan, 70.0f, 78.0f, 85.0f, 92.0f, 98.0f, 105.0f};
        constexpr std::array<float, 7> kBatteryHot = {kNan, 42.0f, 45.0f, 48.0f, 52.0f, 56.0f, 60.0f};

        const std::array<ThermalThresholdSpec, 5> kSpecs = {{
            {static_cast<int32_t>(ThermalSensorType::Cpu), "qiv-cpu", kSiliconHot, kColdNone},
            {static_cast<int32_t>(ThermalSensorType::Gpu), "qiv-gpu", kSiliconHot, kColdNone},
            {static_cast<int32_t>(ThermalSensorType::Battery), "qiv-battery", kBatteryHot, kColdNone},
            {static_cast<int32_t>(ThermalSensorType::Skin), "qiv-skin", kSkinHot, kColdNone},
            {static_cast<int32_t>(ThermalSensorType::PowerAmplifier), "qiv-pa", kSkinHot, kColdNone},
        }};

        std::vector<ThermalThresholdSpec> out;
        out.reserve(filter_type.has_value() ? 1u : kSpecs.size());
        for (const auto& spec : kSpecs) {
            if (!filter_type.has_value() || spec.type == *filter_type) {
                out.push_back(spec);
            }
        }
        return out;
    }

    // Clamps any negative or extreme horizon cleanly and always returns finite nominal skin temp.
    [[nodiscard]] static constexpr float forecast_skin_temperature_c(int32_t forecast_seconds) noexcept {
        (void)forecast_seconds;
        return kNominalSkinC;
    }
};

// Bounded, leak-free ADPF hint session & power mode state tracker.
// Caller (AIDL service) serializes concurrent IPC calls under a mutex.
class PowerSessionTracker {
public:
    static constexpr size_t kMaxHintSessions = 128u;
    static constexpr size_t kMaxHintSessionsPerUid = 32u;
    static constexpr size_t kMaxTidsPerSession = 64u;
    static constexpr int64_t kMaxTargetDurationNs = 1'000'000'000LL;
    static constexpr uint32_t kMaxModeBits = 64u;

    struct SessionRecord {
        uint64_t id = 0ULL;
        int32_t tgid = 0;
        int32_t uid = 0;
        int64_t target_ns = 0LL;
        bool paused = false;
        std::vector<int32_t> tids;
    };

    [[nodiscard]] bool set_mode(uint32_t mode_id, bool enabled) noexcept {
        if (mode_id >= kMaxModeBits) {
            return false;
        }
        const uint64_t bit = 1ULL << mode_id;
        if (enabled) {
            mode_mask_ |= bit;
        } else {
            mode_mask_ &= ~bit;
        }
        return true;
    }

    [[nodiscard]] bool is_mode_active(uint32_t mode_id) const noexcept {
        if (mode_id >= kMaxModeBits) {
            return false;
        }
        return (mode_mask_ & (1ULL << mode_id)) != 0ULL;
    }

    [[nodiscard]] std::optional<uint64_t> create_session(
        int32_t tgid,
        int32_t uid,
        std::span<const int32_t> tids,
        int64_t target_ns) {
        if (!tids_valid(tids)) {
            return std::nullopt;
        }
        if (target_ns <= 0LL || target_ns > kMaxTargetDurationNs) {
            return std::nullopt;
        }
        if (sessions_.size() >= kMaxHintSessions) {
            return std::nullopt;
        }
        const auto uid_it = uid_counts_.find(uid);
        if (uid_it != uid_counts_.end() && uid_it->second >= kMaxHintSessionsPerUid) {
            return std::nullopt;
        }
        const uint64_t id = next_id_++;
        SessionRecord rec{};
        rec.id = id;
        rec.tgid = tgid;
        rec.uid = uid;
        rec.target_ns = target_ns;
        rec.tids.assign(tids.begin(), tids.end());
        sessions_.emplace(id, std::move(rec));
        ++uid_counts_[uid];
        return id;
    }

    [[nodiscard]] bool update_target(uint64_t id, int64_t target_ns) noexcept {
        if (target_ns <= 0LL || target_ns > kMaxTargetDurationNs) {
            return false;
        }
        const auto it = sessions_.find(id);
        if (it == sessions_.end()) {
            return false;
        }
        it->second.target_ns = target_ns;
        return true;
    }

    [[nodiscard]] bool update_threads(uint64_t id, std::span<const int32_t> tids) {
        if (!tids_valid(tids)) {
            return false;
        }
        const auto it = sessions_.find(id);
        if (it == sessions_.end()) {
            return false;
        }
        it->second.tids.assign(tids.begin(), tids.end());
        return true;
    }

    [[nodiscard]] bool set_paused(uint64_t id, bool paused) noexcept {
        const auto it = sessions_.find(id);
        if (it == sessions_.end()) {
            return false;
        }
        it->second.paused = paused;
        return true;
    }

    [[nodiscard]] bool close_session(uint64_t id) noexcept {
        const auto it = sessions_.find(id);
        if (it == sessions_.end()) {
            return false;
        }
        const int32_t uid = it->second.uid;
        sessions_.erase(it);
        if (const auto uit = uid_counts_.find(uid); uit != uid_counts_.end()) {
            if (uit->second <= 1u) {
                uid_counts_.erase(uit);
            } else {
                --uit->second;
            }
        }
        return true;
    }

    [[nodiscard]] size_t active_session_count() const noexcept {
        return sessions_.size();
    }

private:
    [[nodiscard]] static bool tids_valid(std::span<const int32_t> tids) noexcept {
        if (tids.empty() || tids.size() > kMaxTidsPerSession) {
            return false;
        }
        for (int32_t tid : tids) {
            if (tid <= 0) {
                return false;
            }
        }
        return true;
    }

    uint64_t mode_mask_ = 0ULL;
    uint64_t next_id_ = 1ULL;
    std::unordered_map<uint64_t, SessionRecord> sessions_;
    std::unordered_map<int32_t, size_t> uid_counts_;
};

// Bounded, duplicate-free callback registry supporting explicit unregister and
// asynchronous binder-death pruning (used by QivThermal for thermal & cooling callbacks).
template <typename T, size_t MaxEntries = 64u>
class BoundedCallbackRegistry {
public:
    static constexpr size_t kMaxEntries = MaxEntries;

    enum class RegisterResult : uint8_t {
        Ok = 0,
        Duplicate,
        Full,
    };

    struct Entry {
        uint64_t token = 0ULL;
        T value;
    };

    [[nodiscard]] RegisterResult register_entry(uint64_t token, T value) {
        for (const auto& e : entries_) {
            if (e.token == token) {
                return RegisterResult::Duplicate;
            }
        }
        if (entries_.size() >= kMaxEntries) {
            return RegisterResult::Full;
        }
        entries_.push_back(Entry{token, std::move(value)});
        return RegisterResult::Ok;
    }

    [[nodiscard]] std::optional<T> take_entry(uint64_t token) noexcept {
        const auto it = std::find_if(
            entries_.begin(), entries_.end(),
            [token](const Entry& e) { return e.token == token; });
        if (it == entries_.end()) {
            return std::nullopt;
        }
        T taken = std::move(it->value);
        entries_.erase(it);
        return taken;
    }

    [[nodiscard]] bool unregister_token(uint64_t token) noexcept {
        return take_entry(token).has_value();
    }

    [[nodiscard]] bool prune_dead_token(uint64_t token) noexcept {
        return unregister_token(token);
    }

    [[nodiscard]] size_t size() const noexcept { return entries_.size(); }
    [[nodiscard]] const std::vector<Entry>& entries() const noexcept { return entries_; }

private:
    std::vector<Entry> entries_;
};

} // namespace qiv::hal

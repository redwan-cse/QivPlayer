// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <algorithm>
#include <cstdint>

namespace qiv::battery {

struct BatteryConfig {
    int32_t boot_min_pct = 91;
    int32_t boot_max_pct = 97;
    int32_t floor_min_pct = 50;
    int32_t floor_max_pct = 60;
    int32_t ceil_min_pct = 90;
    int32_t ceil_max_pct = 95;
    int64_t discharge_step_sec = 240; // ~4 minutes per 1% drop
    int64_t charge_step_sec = 90;     // ~1.5 minutes per 1% charge
    int32_t full_charge_uah = 5000000; // 5000 mAh flagship pack
};

struct BatterySnapshot {
    bool charging = false;
    bool ac_online = false;
    int32_t level_pct = 94;
    int32_t voltage_mv = 4260;
    int32_t temperature_tenths_c = 312;
    int32_t current_ua = -420000;
    int32_t current_avg_ua = -410000;
    int32_t charge_counter_uah = 4700000;
    int32_t full_charge_uah = 5000000;
    int64_t energy_counter_nwh = 18095000000LL;
    int32_t cycle_count = 0;
    int32_t discharge_floor_pct = 55;
    int32_t charge_stop_pct = 93;
};

// Pure C++23 realistic smartphone battery lifecycle model.
// - Always boots unplugged (DISCHARGING) at a randomized level in [boot_min_pct, boot_max_pct] (91..97%).
// - Gradually drains over time to a randomized floor in [floor_min_pct, floor_max_pct] (50..60%).
// - Switches to AC charging up to a randomized ceiling in [ceil_min_pct, ceil_max_pct] (90..95%),
//   then unplugs (stops charging) and cycles with freshly randomized targets.
// - Zero background threads or polling: evaluates cleanly from monotonic CLOCK_BOOTTIME seconds.
class BatteryModel {
public:
    explicit BatteryModel(uint64_t seed, int64_t boot_time_sec = 0, BatteryConfig cfg = {}) noexcept
        : cfg_(sanitize_config(cfg)),
          rng_(seed != 0ULL ? seed : 0x9E3779B97F4A7C15ULL),
          last_time_sec_(boot_time_sec),
          charging_(false) {
        // Warm up xorshift64* state so sequential small seeds decorrelate immediately.
        (void)next_u64();
        (void)next_u64();
        level_pct_ = rand_range(cfg_.boot_min_pct, cfg_.boot_max_pct);
        discharge_floor_pct_ = rand_range(cfg_.floor_min_pct, cfg_.floor_max_pct);
        charge_stop_pct_ = rand_range(cfg_.ceil_min_pct, cfg_.ceil_max_pct);
        step_period_sec_ = pick_step_period(false);
    }

    [[nodiscard]] BatterySnapshot sample(int64_t now_sec) noexcept {
        if (now_sec > last_time_sec_) {
            // Overflow-free unsigned delta clamped to 24 h to stay O(1) bounded under hostile/resumed clocks.
            const uint64_t diff_u64 =
                static_cast<uint64_t>(now_sec) - static_cast<uint64_t>(last_time_sec_);
            const int64_t raw_delta =
                (diff_u64 > 86400ULL) ? 86400LL : static_cast<int64_t>(diff_u64);
            last_time_sec_ = now_sec;
            accum_sec_ += raw_delta;

            // Bounded iteration cap prevents runaway loops even under pathological configs.
            for (int steps = 0; steps < 2048 && accum_sec_ >= step_period_sec_; ++steps) {
                accum_sec_ -= step_period_sec_;
                advance_one_percent();
                step_period_sec_ = pick_step_period(charging_);
            }
            if (accum_sec_ >= step_period_sec_) {
                accum_sec_ %= step_period_sec_;
            }
        }
        return build_snapshot();
    }

private:
    static constexpr BatteryConfig sanitize_config(BatteryConfig c) noexcept {
        c.boot_min_pct = std::clamp(c.boot_min_pct, 10, 99);
        c.boot_max_pct = std::clamp(c.boot_max_pct, c.boot_min_pct, 99);
        c.floor_min_pct = std::clamp(c.floor_min_pct, 5, 85);
        c.floor_max_pct = std::clamp(c.floor_max_pct, c.floor_min_pct, 88);
        c.ceil_min_pct = std::clamp(c.ceil_min_pct, c.floor_max_pct + 2, 99);
        c.ceil_max_pct = std::clamp(c.ceil_max_pct, c.ceil_min_pct, 99);
        c.discharge_step_sec = std::clamp<int64_t>(c.discharge_step_sec, 10, 3600);
        c.charge_step_sec = std::clamp<int64_t>(c.charge_step_sec, 10, 3600);
        c.full_charge_uah = std::clamp(c.full_charge_uah, 1000000, 10000000);
        return c;
    }

    uint64_t next_u64() noexcept {
        uint64_t x = rng_;
        x ^= x >> 12;
        x ^= x << 25;
        x ^= x >> 27;
        rng_ = x;
        return x * 0x2545F4914F6CDD1DULL;
    }

    int32_t rand_range(int32_t lo, int32_t hi) noexcept {
        if (hi <= lo) {
            return lo;
        }
        const uint64_t span = static_cast<uint64_t>(hi - lo) + 1ULL;
        return lo + static_cast<int32_t>(next_u64() % span);
    }

    int64_t pick_step_period(bool is_charging) noexcept {
        const int64_t base = is_charging ? cfg_.charge_step_sec : cfg_.discharge_step_sec;
        const int64_t jitter_max = std::max<int64_t>(1, base / 8);
        const int64_t offset = static_cast<int64_t>(rand_range(
            static_cast<int32_t>(-jitter_max),
            static_cast<int32_t>(jitter_max)));
        return std::max<int64_t>(10, base + offset);
    }

    void advance_one_percent() noexcept {
        if (!charging_) {
            if (level_pct_ > discharge_floor_pct_) {
                --level_pct_;
            }
            if (level_pct_ <= discharge_floor_pct_) {
                charging_ = true;
                charge_stop_pct_ = rand_range(cfg_.ceil_min_pct, cfg_.ceil_max_pct);
            }
        } else {
            if (level_pct_ < charge_stop_pct_) {
                ++level_pct_;
            }
            if (level_pct_ >= charge_stop_pct_) {
                charging_ = false;
                ++cycle_count_;
                discharge_floor_pct_ = rand_range(cfg_.floor_min_pct, cfg_.floor_max_pct);
            }
        }
        level_pct_ = std::clamp(level_pct_, 1, 100);
    }

    [[nodiscard]] BatterySnapshot build_snapshot() noexcept {
        BatterySnapshot s{};
        s.charging = charging_;
        s.ac_online = charging_;
        s.level_pct = std::clamp(level_pct_, 1, 100);
        s.full_charge_uah = cfg_.full_charge_uah;
        s.charge_counter_uah = static_cast<int32_t>(
            (static_cast<int64_t>(s.level_pct) * static_cast<int64_t>(cfg_.full_charge_uah)) / 100LL);

        // Smooth Li-ion open-circuit voltage (3650 mV @ 0% -> 4340 mV @ 100%) + polarization while charging.
        const int32_t ocv_mv = 3650 + (s.level_pct * 690) / 100;
        const int32_t mv_jitter = rand_range(-8, 8);
        const int32_t raw_mv = ocv_mv + (charging_ ? 110 : 0) + mv_jitter;
        s.voltage_mv = std::clamp(raw_mv, 3650, 4400);

        if (charging_) {
            s.current_ua = rand_range(1250000, 1750000);
            s.current_avg_ua = std::clamp(s.current_ua + rand_range(-40000, 40000), 1100000, 1850000);
            s.temperature_tenths_c = rand_range(330, 368); // 33.0..36.8 C while charging
        } else {
            s.current_ua = -rand_range(320000, 580000);
            s.current_avg_ua = -std::clamp(-s.current_ua + rand_range(-25000, 25000), 280000, 620000);
            s.temperature_tenths_c = rand_range(295, 335); // 29.5..33.5 C active discharging
        }

        // Energy counter in nWh: charge_uah * nominal_voltage_mv -> (uAh * mV) = nWh.
        s.energy_counter_nwh =
            static_cast<int64_t>(s.charge_counter_uah) * static_cast<int64_t>(s.voltage_mv);
        s.cycle_count = cycle_count_;
        s.discharge_floor_pct = discharge_floor_pct_;
        s.charge_stop_pct = charge_stop_pct_;
        return s;
    }

    BatteryConfig cfg_{};
    uint64_t rng_ = 0x9E3779B97F4A7C15ULL;
    int64_t last_time_sec_ = 0;
    int64_t accum_sec_ = 0;
    int64_t step_period_sec_ = 240;
    bool charging_ = false;
    int32_t level_pct_ = 94;
    int32_t discharge_floor_pct_ = 55;
    int32_t charge_stop_pct_ = 93;
    int32_t cycle_count_ = 0;
};

} // namespace qiv::battery

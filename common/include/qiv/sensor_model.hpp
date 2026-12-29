// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <cstdint>

namespace qiv::sensors {

struct Vec3f {
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
};

// Pure C++23 bounded MEMS micro-noise and orientation-aware sensor synthesis model.
// Invoked strictly while a sensor is actively subscribed (0.0% idle CPU when unsubscribed).
class MemsSensorModel {
public:
    static constexpr float kStandardGravity = 9.80665f;
    static constexpr float kProximityFarCm = 5.0f;

    explicit MemsSensorModel(uint64_t seed = 0xD1B54A32D192ED03ULL) noexcept
        : rng_(seed != 0ULL ? seed : 0xD1B54A32D192ED03ULL) {
        (void)next_u64();
    }

    [[nodiscard]] Vec3f sample_accel(int32_t orientation_deg = 0) noexcept {
        // Orientation projection: 0=flat (+Z), 90=landscape (+X), 180=inverted portrait (-Y), 270=reverse landscape (-X).
        Vec3f base{0.0f, 0.0f, kStandardGravity};
        const int32_t norm = ((orientation_deg % 360) + 360) % 360;
        if (norm >= 45 && norm < 135) {
            base = Vec3f{kStandardGravity, 0.0f, 0.0f};
        } else if (norm >= 135 && norm < 225) {
            base = Vec3f{0.0f, -kStandardGravity, 0.0f};
        } else if (norm >= 225 && norm < 315) {
            base = Vec3f{-kStandardGravity, 0.0f, 0.0f};
        }
        constexpr float kAccelNoiseAmp = 0.015f; // m/s^2 bounded triangular noise
        return Vec3f{
            base.x + triangular_noise(kAccelNoiseAmp),
            base.y + triangular_noise(kAccelNoiseAmp),
            base.z + triangular_noise(kAccelNoiseAmp),
        };
    }

    [[nodiscard]] Vec3f sample_gyro() noexcept {
        constexpr float kGyroNoiseAmp = 0.002f; // rad/s bounded resting MEMS bias jitter
        return Vec3f{
            triangular_noise(kGyroNoiseAmp),
            triangular_noise(kGyroNoiseAmp),
            triangular_noise(kGyroNoiseAmp),
        };
    }

    [[nodiscard]] Vec3f sample_magnetometer() noexcept {
        // Realistic mid-latitude geomagnetic vector (~47.2 uT total magnitude, inside 25..65 uT Earth range).
        constexpr float kMagNoiseAmp = 0.35f; // uT
        return Vec3f{
            21.5f + triangular_noise(kMagNoiseAmp),
            4.2f + triangular_noise(kMagNoiseAmp),
            -41.8f + triangular_noise(kMagNoiseAmp),
        };
    }

    [[nodiscard]] float sample_light_lux() noexcept {
        return 240.0f + triangular_noise(1.5f);
    }

    [[nodiscard]] float sample_pressure_hpa() noexcept {
        return 1013.25f + triangular_noise(0.08f);
    }

    [[nodiscard]] float sample_ambient_temp_c() noexcept {
        return 24.5f + triangular_noise(0.15f);
    }

    [[nodiscard]] float sample_humidity_pct() noexcept {
        return 48.0f + triangular_noise(0.4f);
    }

    [[nodiscard]] float sample_proximity_cm() const noexcept {
        // Unobstructed far state == maxRange (5.0 cm) so phone-to-ear heuristics never blank display.
        return kProximityFarCm;
    }

private:
    uint64_t next_u64() noexcept {
        uint64_t x = rng_;
        x ^= x >> 12;
        x ^= x << 25;
        x ^= x >> 27;
        rng_ = x;
        return x * 0x2545F4914F6CDD1DULL;
    }

    // Zero-mean bounded triangular noise strictly in [-amp, +amp].
    float triangular_noise(float amp) noexcept {
        const uint64_t r = next_u64();
        const float u1 = static_cast<float>(r & 0xFFFFFFu) * (1.0f / 16777216.0f);
        const float u2 = static_cast<float>((r >> 24) & 0xFFFFFFu) * (1.0f / 16777216.0f);
        return (u1 - u2) * amp;
    }

    uint64_t rng_ = 0xD1B54A32D192ED03ULL;
};

} // namespace qiv::sensors

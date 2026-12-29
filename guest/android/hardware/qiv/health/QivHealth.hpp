// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <health-impl/Health.h>
#include <qiv/battery_model.hpp>

#include <memory>
#include <mutex>
#include <string_view>

namespace aidl::android::hardware::health {

// QivPlayer AIDL V4 Health HAL backed by qiv::battery::BatteryModel.
// Boots unplugged (DISCHARGING) at a randomized 91..97% level, drains gradually to 50..60%,
// charges up to 90..95%, and stops charging again at 0.0% idle CPU via 60s wakealarms.
class QivHealth final : public Health {
  public:
    QivHealth(std::string_view instance_name, std::unique_ptr<struct healthd_config>&& config);
    ~QivHealth() override = default;

    void OnInit(HalHealthLoop* hal_health_loop, struct healthd_config* config) override;

    ndk::ScopedAStatus getChargeCounterUah(int32_t* out) override;
    ndk::ScopedAStatus getCurrentNowMicroamps(int32_t* out) override;
    ndk::ScopedAStatus getCurrentAverageMicroamps(int32_t* out) override;
    ndk::ScopedAStatus getCapacity(int32_t* out) override;
    ndk::ScopedAStatus getChargeStatus(BatteryStatus* out) override;
    ndk::ScopedAStatus getEnergyCounterNwh(int64_t* out) override;

  protected:
    void UpdateHealthInfo(HealthInfo* health_info) override;

  private:
    static int64_t monotonic_boottime_sec() noexcept;
    static uint64_t make_boot_seed() noexcept;

    qiv::battery::BatterySnapshot sample_locked() noexcept;

    std::mutex mu_;
    qiv::battery::BatteryModel model_;
};

}  // namespace aidl::android::hardware::health

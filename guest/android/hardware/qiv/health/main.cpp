// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "QivHealth.hpp"

#include <android-base/logging.h>
#include <android/binder_interface_utils.h>
#include <health/utils.h>

#include <memory>
#include <string_view>

using aidl::android::hardware::health::HalHealthLoop;
using aidl::android::hardware::health::QivHealth;

static constexpr const char* gInstanceName = "default";

int main(int /*argc*/, char** /*argv*/) {
    auto config = std::make_unique<healthd_config>();
    ::android::hardware::health::InitHealthdConfig(config.get());
    config->periodic_chores_interval_fast = 60;
    config->periodic_chores_interval_slow = 60;

    auto binder = ndk::SharedRefBase::make<QivHealth>(gInstanceName, std::move(config));
    LOG(INFO) << "Starting QivPlayer AIDL V4 Health HAL.";

    auto hal_health_loop = std::make_shared<HalHealthLoop>(binder, binder);
    return hal_health_loop->StartLoop();
}

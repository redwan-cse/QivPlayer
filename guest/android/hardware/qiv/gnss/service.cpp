// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#define LOG_TAG "QivGnssHal"

#include "QivGnss.hpp"

#include <android-base/logging.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>

#include <cstdlib>
#include <memory>
#include <string>

int main() {
    android::base::InitLogging(nullptr, android::base::LogdLogger(android::base::SYSTEM));
    android::base::SetDefaultTag("QivGnssHal");

    ABinderProcess_setThreadPoolMaxThreadCount(2);
    ABinderProcess_startThreadPool();

    auto hal = ndk::SharedRefBase::make<aidl::android::hardware::gnss::qiv::QivGnss>();
    const std::string instance =
        std::string(aidl::android::hardware::gnss::qiv::QivGnss::descriptor) + "/default";
    const binder_status_t status =
        AServiceManager_addService(hal->asBinder().get(), instance.c_str());
    CHECK_EQ(status, STATUS_OK);

    LOG(INFO) << "QivPlayer Virtual GNSS AIDL V7 HAL registered as " << instance;
    ABinderProcess_joinThreadPool();
    return EXIT_FAILURE;
}

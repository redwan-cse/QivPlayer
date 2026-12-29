// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#define LOG_TAG "QivPower"

#include "QivPower.hpp"

#include <android/binder_manager.h>
#include <android/binder_process.h>
#include <log/log.h>

#include <string>

int main() {
    ABinderProcess_setThreadPoolMaxThreadCount(2);
    auto service = ndk::SharedRefBase::make<qiv::power::QivPower>();
    const std::string instance = std::string(
        aidl::android::hardware::power::IPower::descriptor) + "/default";
    const binder_status_t status = AServiceManager_addService(
        service->asBinder().get(), instance.c_str());
    if (status != STATUS_OK) {
        ALOGE("QivPower: failed to register %s (%d)", instance.c_str(), status);
        return 1;
    }
    ABinderProcess_joinThreadPool();
    return 0;
}

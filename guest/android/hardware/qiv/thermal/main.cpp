// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#define LOG_TAG "QivThermal"

#include "QivThermal.hpp"

#include <android/binder_manager.h>
#include <android/binder_process.h>
#include <log/log.h>

#include <string>

int main() {
    ABinderProcess_setThreadPoolMaxThreadCount(1);
    auto service = ndk::SharedRefBase::make<qiv::thermal::QivThermal>();
    const std::string instance = std::string(
        aidl::android::hardware::thermal::IThermal::descriptor) + "/default";
    const binder_status_t status = AServiceManager_addService(
        service->asBinder().get(), instance.c_str());
    if (status != STATUS_OK) {
        ALOGE("QivThermal: failed to register %s (%d)", instance.c_str(), status);
        return 1;
    }
    ABinderProcess_joinThreadPool();
    return 0;
}

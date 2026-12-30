// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#define LOG_TAG "QivMemtrack"

#include "QivMemtrack.hpp"

#include <android/binder_manager.h>
#include <android/binder_process.h>
#include <log/log.h>

#include <string>

int main() {
    ABinderProcess_setThreadPoolMaxThreadCount(2);
    auto service = ndk::SharedRefBase::make<qiv::memtrack::QivMemtrack>();
    const std::string instance = std::string(
        aidl::android::hardware::memtrack::IMemtrack::descriptor) + "/default";
    const binder_status_t status = AServiceManager_addService(
        service->asBinder().get(), instance.c_str());
    if (status != STATUS_OK) {
        ALOGE("QivMemtrack: failed to register %s (%d)", instance.c_str(), status);
        return 1;
    }
    ABinderProcess_joinThreadPool();
    return 0;
}

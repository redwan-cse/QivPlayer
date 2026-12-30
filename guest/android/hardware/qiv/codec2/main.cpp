// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#define LOG_TAG "android.hardware.media.c2-service.qiv"

#include "QivC2Store.hpp"

#include <android/binder_manager.h>
#include <android/binder_process.h>
#include <codec2/aidl/ComponentStore.h>
#include <log/log.h>
#include <minijail.h>

#include <csignal>
#include <memory>
#include <string>

namespace {
constexpr char kBaseSeccompPolicyPath[] =
    "/vendor/etc/seccomp_policy/qiv-codec2-x86_64.policy";
constexpr char kExtSeccompPolicyPath[] =
    "/vendor/etc/seccomp_policy/qiv-codec2-extended-x86_64.policy";
constexpr uint32_t kThreadCount = 8u;
} // namespace

int main() {
    std::signal(SIGPIPE, SIG_IGN);
    android::SetUpMinijail(kBaseSeccompPolicyPath, kExtSeccompPolicyPath);

    ABinderProcess_setThreadPoolMaxThreadCount(kThreadCount);
    ABinderProcess_startThreadPool();

    using namespace ::aidl::android::hardware::media::c2;
    auto impl = std::make_shared<qiv::codec2::QivC2Store>();
    auto service = ::ndk::SharedRefBase::make<utils::ComponentStore>(std::move(impl));
    if (!service) {
        ALOGE("android.hardware.media.c2-service.qiv: failed to construct AIDL ComponentStore");
        return 1;
    }

    const std::string instance = std::string(IComponentStore::descriptor) + "/default";
    const binder_status_t status = AServiceManager_addService(
        service->asBinder().get(), instance.c_str());
    if (status != STATUS_OK) {
        ALOGE("android.hardware.media.c2-service.qiv: AServiceManager_addService(%s) failed (%d)",
              instance.c_str(), status);
        return 1;
    }

    ALOGI("android.hardware.media.c2-service.qiv: registered %s", instance.c_str());
    ABinderProcess_joinThreadPool();
    return 0;
}

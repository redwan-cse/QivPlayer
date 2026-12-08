// SPDX-License-Identifier: Apache-2.0
/*
 * Copyright (C) 2023-2024 The Android Open Source Project
 * Adapted for QivPlayer virtual SIM & carrier reporting.
 */

#include "impl/RadioConfig.h"
#include "impl/RadioData.h"
#include "impl/RadioModem.h"
#include "impl/RadioNetwork.h"
#include "impl/RadioSim.h"
#include "qiv_radio_identity.hpp"

#include <android-base/logging.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>
#include <cutils/properties.h>

#include <memory>
#include <string>
#include <vector>

namespace android::hardware::radio::service {

using namespace std::string_literals;

static std::vector<std::shared_ptr<ndk::ICInterface>> gPublishedHals;

static qiv::radio::RadioIdentity loadQivRadioIdentity() {
    char carrier[PROPERTY_VALUE_MAX]{};
    char mcc_mnc[PROPERTY_VALUE_MAX]{};
    char imei[PROPERTY_VALUE_MAX]{};
    char msisdn[PROPERTY_VALUE_MAX]{};
    property_get("ro.boot.qiv_carrier", carrier, "T-Mobile");
    property_get("ro.boot.qiv_mcc_mnc", mcc_mnc, "310260");
    property_get("ro.boot.qiv_imei", imei, "");
    property_get("ro.boot.qiv_msisdn", msisdn, "");
    return qiv::radio::parse_radio_identity(carrier, mcc_mnc, imei, msisdn);
}

static void publishRadioConfig(const qiv::radio::RadioIdentity& id) {
    const auto instance = RadioConfig::descriptor + "/default"s;
    LOG(INFO) << "Publishing " << instance;
    auto aidlHal = ndk::SharedRefBase::make<RadioConfig>(id);
    gPublishedHals.push_back(aidlHal);
    const auto status = AServiceManager_addService(aidlHal->asBinder().get(), instance.c_str());
    CHECK_EQ(status, STATUS_OK);
}

template <typename T>
static void publishRadioHal(const std::string& slot,
                            std::shared_ptr<minimal::SlotContext> context,
                            const qiv::radio::RadioIdentity& id) {
    const auto instance = T::descriptor + "/"s + slot;
    if (!AServiceManager_isDeclared(instance.c_str())) {
        LOG(INFO) << instance << " is not declared in VINTF";
        return;
    }
    LOG(INFO) << "Publishing " << instance;
    auto aidlHal = ndk::SharedRefBase::make<T>(context, id);
    gPublishedHals.push_back(aidlHal);
    context->addHal(aidlHal);
    const auto status = AServiceManager_addService(aidlHal->asBinder().get(), instance.c_str());
    CHECK_EQ(status, STATUS_OK);
}

void main() {
    base::InitLogging(nullptr, base::LogdLogger(base::RADIO));
    base::SetDefaultTag("qiv-radio");
    base::SetMinimumLogSeverity(base::INFO);

    const auto id = loadQivRadioIdentity();
    LOG(INFO) << "QivPlayer virtual SIM Radio HAL starting (carrier=" << id.carrier_name
              << " plmn=" << id.mcc_mnc << ")";

    // Single-threaded, purely event-driven Binder service (0 background polling threads).
    ABinderProcess_setThreadPoolMaxThreadCount(1);
    ABinderProcess_startThreadPool();

    auto slot1Context = std::make_shared<minimal::SlotContext>(1);
    publishRadioConfig(id);
    publishRadioHal<RadioData>("slot1", slot1Context, id);
    publishRadioHal<RadioModem>("slot1", slot1Context, id);
    publishRadioHal<RadioNetwork>("slot1", slot1Context, id);
    publishRadioHal<RadioSim>("slot1", slot1Context, id);

    slot1Context->setConnected();
    LOG(INFO) << "QivPlayer virtual SIM Radio HAL operational";
    ABinderProcess_joinThreadPool();
    LOG(FATAL) << "QivPlayer virtual SIM Radio HAL exited unexpectedly";
}

}  // namespace android::hardware::radio::service

int main() {
    android::hardware::radio::service::main();
    return EXIT_FAILURE;
}

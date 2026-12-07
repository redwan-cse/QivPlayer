// SPDX-License-Identifier: Apache-2.0
#include "RadioNetwork.h"

#include <libminradio/debug.h>
#include <libminradio/network/structs.h>
#include <libminradio/response.h>

#define RADIO_MODULE "QivNetwork"

namespace android::hardware::radio::service {

using ::aidl::android::hardware::radio::RadioConst;
using ::android::hardware::radio::minimal::noError;
using ::ndk::ScopedAStatus;
namespace aidl = ::aidl::android::hardware::radio::network;
namespace aidlRadio = ::aidl::android::hardware::radio;
constexpr auto ok = &ScopedAStatus::ok;

aidl::RegStateResult RadioNetwork::buildHomeLteState() const {
    aidl::CellIdentityLte cellid{
            .mcc = id_.mcc,
            .mnc = id_.mnc,
            .ci = 12345,
            .pci = 102,
            .tac = 1040,
            .earfcn = 103,
            .operatorNames =
                    {
                            .alphaLong = id_.carrier_name,
                            .alphaShort = id_.carrier_name,
                            .operatorNumeric = id_.mcc_mnc,
                            .status = aidl::OperatorInfo::STATUS_CURRENT,
                    },
            .bandwidth = 20000,
            .additionalPlmns = {},
            .csgInfo = std::nullopt,
            .bands =
                    {
                            aidl::EutranBands::BAND_2,
                            aidl::EutranBands::BAND_4,
                    },
    };
    return aidl::RegStateResult{
            .regState = aidl::RegState::REG_HOME,
            .rat = aidlRadio::RadioTechnology::LTE,
            .reasonForDenial = aidl::RegistrationFailCause::NONE,
            .cellIdentity = cellid,
            .registeredPlmn = id_.mcc_mnc,
            .accessTechnologySpecificInfo = aidl::EutranRegistrationInfo{},
    };
}

ScopedAStatus RadioNetwork::getDataRegistrationState(int32_t serial) {
    LOG_CALL;
    respond()->getDataRegistrationStateResponse(noError(serial), buildHomeLteState());
    return ok();
}

ScopedAStatus RadioNetwork::getVoiceRegistrationState(int32_t serial) {
    LOG_CALL;
    respond()->getVoiceRegistrationStateResponse(noError(serial), buildHomeLteState());
    return ok();
}

ScopedAStatus RadioNetwork::getSignalStrength(int32_t serial) {
    LOG_CALL;
    auto signal = minimal::structs::makeSignalStrength();
    signal.lte = {
            30,   // signalStrength (0-31)
            90,   // rsrp (-90 dBm)
            8,    // rsrq (-8 dB)
            150,  // rssnr (15.0 dB)
            12,   // cqi
            RadioConst::VALUE_UNAVAILABLE,
            RadioConst::VALUE_UNAVAILABLE,
    };
    respond()->getSignalStrengthResponse(noError(serial), signal);
    return ok();
}

}  // namespace android::hardware::radio::service

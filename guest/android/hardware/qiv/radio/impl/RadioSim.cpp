// SPDX-License-Identifier: Apache-2.0
#include "RadioSim.h"

#include <libminradio/debug.h>
#include <libminradio/response.h>
#include <libminradio/sim/Filesystem.h>
#include <libminradio/sim/IccUtils.h>

#include <algorithm>
#include <cstdint>
#include <vector>

#define RADIO_MODULE "QivSim"

namespace android::hardware::radio::service {

using ::android::hardware::radio::minimal::noError;
using ::ndk::ScopedAStatus;
namespace aidl = ::aidl::android::hardware::radio::sim;
namespace aidlConfig = ::aidl::android::hardware::radio::config;
constexpr auto ok = &ScopedAStatus::ok;

RadioSim::RadioSim(std::shared_ptr<minimal::SlotContext> context, qiv::radio::RadioIdentity id)
    : minimal::RadioSim(std::move(context)), id_(std::move(id)) {
    setIccid(id_.iccid);

    // EF_AD (0x6FAD): byte 3 carries the exact MNC digit length (2 or 3) for SIMRecords IMSI parsing.
    const uint8_t mnc_len = static_cast<uint8_t>(id_.mnc.size());
    std::vector<uint8_t> ad_bytes = {0x00u, 0x00u, 0x00u, mnc_len};
    mFilesystem->write(minimal::sim::paths::ad, std::move(ad_bytes));

    // EF_SPN (0x6F46): byte 0 = display condition (0x01), bytes 1..16 = carrier name padded with 0xFF.
    std::vector<uint8_t> spn_bytes(17u, 0xFFu);
    spn_bytes[0] = 0x01u;
    const size_t copy_len = std::min<size_t>(id_.carrier_name.size(), 16u);
    for (size_t i = 0u; i < copy_len; ++i) {
        spn_bytes[1u + i] = static_cast<uint8_t>(id_.carrier_name[i]);
    }
    const minimal::sim::Filesystem::Path ef_spn{0x6F46, "3F007FFF"};
    mFilesystem->write(ef_spn, std::move(spn_bytes));

    mFilesystem->write(minimal::sim::paths::msisdn, minimal::sim::encodeMsisdn("+15550100123"));
}

ScopedAStatus RadioSim::getIccCardStatus(int32_t serial) {
    LOG_CALL;
    aidl::CardStatus cardStatus{
            .cardState = aidl::CardStatus::STATE_PRESENT,
            .universalPinState = aidl::PinState::DISABLED,
            .gsmUmtsSubscriptionAppIndex = 0,
            .imsSubscriptionAppIndex = -1,
            .applications =
                    {
                            aidl::AppStatus{
                                    .appType = aidl::AppStatus::APP_TYPE_USIM,
                                    .appState = aidl::AppStatus::APP_STATE_READY,
                                    .persoSubstate = aidl::PersoSubstate::READY,
                            },
                    },
            .atr = "",
            .iccid = getIccid().value_or(id_.iccid),
            .eid = "QivSimSlot1",
            .slotMap =
                    {
                            .physicalSlotId = 0,
                            .portId = 0,
                    },
            .supportedMepMode = aidlConfig::MultipleEnabledProfilesMode::NONE,
    };
    respond()->getIccCardStatusResponse(noError(serial), cardStatus);
    return ok();
}

ScopedAStatus RadioSim::getImsiForApp(int32_t serial, const std::string& aid) {
    LOG_CALL << aid;
    respond()->getImsiForAppResponse(noError(serial), id_.imsi);
    return ok();
}

}  // namespace android::hardware::radio::service

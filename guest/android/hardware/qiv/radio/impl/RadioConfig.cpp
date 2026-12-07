// SPDX-License-Identifier: Apache-2.0
#include "RadioConfig.h"

#include <aidl/android/hardware/radio/sim/CardStatus.h>
#include <libminradio/debug.h>
#include <libminradio/response.h>

#define RADIO_MODULE "QivConfig"

namespace android::hardware::radio::service {

using ::android::hardware::radio::minimal::noError;
using ::ndk::ScopedAStatus;
namespace aidl = ::aidl::android::hardware::radio::config;
namespace aidlSim = ::aidl::android::hardware::radio::sim;
constexpr auto ok = &ScopedAStatus::ok;

ScopedAStatus RadioConfig::getSimSlotsStatus(int32_t serial) {
    LOG_CALL;
    aidl::SimSlotStatus simslot1Status{
            .cardState = aidlSim::CardStatus::STATE_PRESENT,
            .atr = "",
            .eid = "QivSimSlot1",
            .portInfo = {{
                    .iccId = id_.iccid,
                    .logicalSlotId = 0,
                    .portActive = true,
            }},
    };
    respond()->getSimSlotsStatusResponse(noError(serial), {simslot1Status});
    return ok();
}

}  // namespace android::hardware::radio::service

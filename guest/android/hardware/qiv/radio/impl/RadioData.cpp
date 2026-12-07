// SPDX-License-Identifier: Apache-2.0
#include "RadioData.h"

#include <aidl/android/hardware/radio/RadioConst.h>
#include <libminradio/debug.h>
#include <libminradio/response.h>

#define RADIO_MODULE "QivData"

namespace android::hardware::radio::service {

using ::aidl::android::hardware::radio::RadioConst;
using ::android::hardware::radio::minimal::noError;
using ::ndk::ScopedAStatus;
namespace aidl = ::aidl::android::hardware::radio::data;
namespace aidlCommon = ::aidl::android::hardware::radio;
constexpr auto ok = &ScopedAStatus::ok;

// QivPlayer routes internet strictly over virtual Wi-Fi (wlan0 -> buried_eth0 -> QivNetDevice).
// Never mutate buried_eth0 from cellular data setup; decline cleanly without retry storms.
ScopedAStatus RadioData::setupDataCall(int32_t serial, aidlCommon::AccessNetwork /*accessNetwork*/,
                                       const aidl::DataProfileInfo& /*dataProfileInfo*/,
                                       bool /*roamingAllowed*/,
                                       aidl::DataRequestReason /*reason*/,
                                       const std::vector<aidl::LinkAddress>& /*addresses*/,
                                       const std::vector<std::string>& /*dnses*/,
                                       int32_t /*pduSessId*/,
                                       const std::optional<aidl::SliceInfo>& /*sliceInfo*/,
                                       bool /*matchAllRuleAllowed*/) {
    LOG_CALL;
    aidl::SetupDataCallResult result{};
    result.cause = aidl::DataCallFailCause::ONLY_SINGLE_BEARER_ALLOWED;
    result.suggestedRetryTime = RadioConst::VALUE_UNAVAILABLE_LONG;
    result.cid = -1;
    result.active = aidl::SetupDataCallResult::DATA_CONNECTION_STATUS_INACTIVE;
    result.type = aidl::PdpProtocolType::IP;
    respond()->setupDataCallResponse(noError(serial), result);
    return ok();
}

}  // namespace android::hardware::radio::service

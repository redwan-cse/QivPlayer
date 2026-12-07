// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "../qiv_radio_identity.hpp"
#include <libminradio/data/RadioData.h>

namespace android::hardware::radio::service {

class RadioData : public minimal::RadioData {
  public:
    RadioData(std::shared_ptr<minimal::SlotContext> context, const qiv::radio::RadioIdentity&)
        : minimal::RadioData(std::move(context)) {}

  protected:
    ::ndk::ScopedAStatus setupDataCall(
            int32_t serial, ::aidl::android::hardware::radio::AccessNetwork accessNetwork,
            const ::aidl::android::hardware::radio::data::DataProfileInfo& dataProfileInfo,
            bool roamingAllowed, ::aidl::android::hardware::radio::data::DataRequestReason reason,
            const std::vector<::aidl::android::hardware::radio::data::LinkAddress>& addresses,
            const std::vector<std::string>& dnses, int32_t pduSessionId,
            const std::optional<::aidl::android::hardware::radio::data::SliceInfo>& sliceInfo,
            bool matchAllRuleAllowed) override;
};

}  // namespace android::hardware::radio::service

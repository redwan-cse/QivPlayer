// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "../qiv_radio_identity.hpp"
#include <libminradio/network/RadioNetwork.h>

namespace android::hardware::radio::service {

class RadioNetwork : public minimal::RadioNetwork {
  public:
    RadioNetwork(std::shared_ptr<minimal::SlotContext> context, qiv::radio::RadioIdentity id)
        : minimal::RadioNetwork(std::move(context)), id_(std::move(id)) {}

  protected:
    ::ndk::ScopedAStatus getDataRegistrationState(int32_t serial) override;
    ::ndk::ScopedAStatus getVoiceRegistrationState(int32_t serial) override;
    ::ndk::ScopedAStatus getSignalStrength(int32_t serial) override;

  private:
    ::aidl::android::hardware::radio::network::RegStateResult buildHomeLteState() const;
    qiv::radio::RadioIdentity id_;
};

}  // namespace android::hardware::radio::service

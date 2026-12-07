// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "../qiv_radio_identity.hpp"
#include <libminradio/sim/RadioSim.h>

namespace android::hardware::radio::service {

class RadioSim : public minimal::RadioSim {
  public:
    RadioSim(std::shared_ptr<minimal::SlotContext> context, qiv::radio::RadioIdentity id);

  protected:
    ::ndk::ScopedAStatus getIccCardStatus(int32_t serial) override;
    ::ndk::ScopedAStatus getImsiForApp(int32_t serial, const std::string& aid) override;

  private:
    qiv::radio::RadioIdentity id_;
};

}  // namespace android::hardware::radio::service

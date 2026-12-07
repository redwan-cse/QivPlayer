// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "../qiv_radio_identity.hpp"
#include <libminradio/modem/RadioModem.h>

namespace android::hardware::radio::service {

class RadioModem : public minimal::RadioModem {
  public:
    RadioModem(std::shared_ptr<minimal::SlotContext> context, qiv::radio::RadioIdentity id);

  protected:
    ::ndk::ScopedAStatus getImei(int32_t serial) override;

  private:
    qiv::radio::RadioIdentity id_;
};

}  // namespace android::hardware::radio::service

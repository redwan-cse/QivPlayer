// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "../qiv_radio_identity.hpp"
#include <libminradio/config/RadioConfig.h>

namespace android::hardware::radio::service {

class RadioConfig : public minimal::RadioConfig {
  public:
    explicit RadioConfig(qiv::radio::RadioIdentity id) : id_(std::move(id)) {}

  protected:
    ::ndk::ScopedAStatus getSimSlotsStatus(int32_t serial) override;

  private:
    qiv::radio::RadioIdentity id_;
};

}  // namespace android::hardware::radio::service

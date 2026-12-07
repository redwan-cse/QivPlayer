// SPDX-License-Identifier: Apache-2.0
#include "RadioModem.h"

#include <libminradio/debug.h>
#include <libminradio/response.h>

#define RADIO_MODULE "QivModem"

namespace android::hardware::radio::service {

using ::aidl::android::hardware::radio::RadioTechnology;
using ::android::hardware::radio::minimal::noError;
using ::ndk::ScopedAStatus;
namespace aidl = ::aidl::android::hardware::radio::modem;
constexpr auto ok = &ScopedAStatus::ok;

RadioModem::RadioModem(std::shared_ptr<minimal::SlotContext> context,
                       qiv::radio::RadioIdentity id)
    : minimal::RadioModem(std::move(context), {{RadioTechnology::LTE, RadioTechnology::HSPA}}),
      id_(std::move(id)) {}

ScopedAStatus RadioModem::getImei(int32_t serial) {
    LOG_CALL;
    aidl::ImeiInfo info{
            .type = aidl::ImeiInfo::ImeiType::PRIMARY,
            .imei = id_.imei,
            .svn = "01",
    };
    respond()->getImeiResponse(noError(serial), info);
    return ok();
}

}  // namespace android::hardware::radio::service

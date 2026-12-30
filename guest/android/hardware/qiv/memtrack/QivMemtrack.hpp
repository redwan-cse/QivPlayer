// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <aidl/android/hardware/memtrack/BnMemtrack.h>

#include <mutex>
#include <vector>

namespace qiv::memtrack {

// Query-only Android 16 AIDL IMemtrack service (0.0% idle CPU: zero polling timers,
// zero extra threads). Translates on-demand getMemory(pid, type) calls into
// QIV_ASG_IOCTL_QUERY_MEMTRACK over /dev/qiv_asg.
class QivMemtrack final : public aidl::android::hardware::memtrack::BnMemtrack {
public:
    QivMemtrack() = default;
    ~QivMemtrack() override;

    ndk::ScopedAStatus getMemory(
        int32_t pid,
        aidl::android::hardware::memtrack::MemtrackType type,
        std::vector<aidl::android::hardware::memtrack::MemtrackRecord>* _aidl_return) override;

    ndk::ScopedAStatus getGpuDeviceInfo(
        std::vector<aidl::android::hardware::memtrack::DeviceInfo>* _aidl_return) override;

private:
    [[nodiscard]] bool ensure_asg_fd_locked() noexcept;

    std::mutex io_mu_;
    int asg_fd_ = -1;
};

} // namespace qiv::memtrack

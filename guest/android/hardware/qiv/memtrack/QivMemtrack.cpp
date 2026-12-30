// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#define LOG_TAG "QivMemtrack"

#include "QivMemtrack.hpp"
#include "memtrack_records.hpp"

#include <qiv/abi/qiv_asg_abi.h>

#include <fcntl.h>
#include <log/log.h>
#include <sys/ioctl.h>
#include <unistd.h>

namespace qiv::memtrack {

using aidl::android::hardware::memtrack::DeviceInfo;
using aidl::android::hardware::memtrack::MemtrackRecord;
using aidl::android::hardware::memtrack::MemtrackType;

static_assert(MemtrackRecord::FLAG_SMAPS_UNACCOUNTED == kFlagSmapsUnaccounted,
              "MemtrackRecord::FLAG_SMAPS_UNACCOUNTED mismatch");
static_assert(MemtrackRecord::FLAG_PRIVATE == kFlagPrivate,
              "MemtrackRecord::FLAG_PRIVATE mismatch");

QivMemtrack::~QivMemtrack() {
    std::lock_guard lock(io_mu_);
    if (asg_fd_ >= 0) {
        ::close(asg_fd_);
        asg_fd_ = -1;
    }
}

bool QivMemtrack::ensure_asg_fd_locked() noexcept {
    if (asg_fd_ >= 0) {
        return true;
    }
    asg_fd_ = ::open("/dev/qiv_asg", O_RDONLY | O_CLOEXEC);
    return asg_fd_ >= 0;
}

ndk::ScopedAStatus QivMemtrack::getMemory(
    int32_t pid,
    MemtrackType type,
    std::vector<MemtrackRecord>* _aidl_return) {
    if (_aidl_return == nullptr) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_NULL_POINTER);
    }
    _aidl_return->clear();

    if (pid < 0) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    if (pid == 0) {
        return ndk::ScopedAStatus::ok();
    }

    QueryKind kind = QueryKind::Other;
    if (type == MemtrackType::GL) {
        kind = QueryKind::Gl;
    } else if (type == MemtrackType::GRAPHICS) {
        kind = QueryKind::Graphics;
    } else {
        return ndk::ScopedAStatus::ok();
    }

    QivAsgMemtrackIoctl req{};
    req.target_uid = 0u;
    req.target_pid = pid;
    {
        std::lock_guard lock(io_mu_);
        if (!ensure_asg_fd_locked()) {
            return ndk::ScopedAStatus::ok();
        }
        if (::ioctl(asg_fd_, QIV_ASG_IOCTL_QUERY_MEMTRACK, &req) < 0) {
            return ndk::ScopedAStatus::ok();
        }
    }

    const auto plain = build_memtrack_records(kind, req.gl_bytes, req.gfx_bytes);
    _aidl_return->reserve(plain.size());
    for (const auto& p : plain) {
        MemtrackRecord rec{};
        rec.flags = p.flags;
        rec.sizeInBytes = static_cast<decltype(rec.sizeInBytes)>(p.size_in_bytes);
        _aidl_return->push_back(rec);
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus QivMemtrack::getGpuDeviceInfo(std::vector<DeviceInfo>* _aidl_return) {
    if (_aidl_return == nullptr) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_NULL_POINTER);
    }
    _aidl_return->clear();
    DeviceInfo info{};
    info.id = 0;
    info.name = "QivPlayer Virtual GPU";
    _aidl_return->push_back(std::move(info));
    return ndk::ScopedAStatus::ok();
}

} // namespace qiv::memtrack

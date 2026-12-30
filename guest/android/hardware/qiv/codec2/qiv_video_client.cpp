// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "qiv_video_client.hpp"

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <log/log.h>
#include <sys/ioctl.h>
#include <unistd.h>

namespace qiv::codec2 {

namespace {
constexpr const char* kVideoDevicePath = "/dev/qiv_video";
} // namespace

std::unique_ptr<QivVideoClient> QivVideoClient::open_default() noexcept {
    const int fd = ::open(kVideoDevicePath, O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        ALOGW("QivVideoClient: failed to open %s: %s", kVideoDevicePath, std::strerror(errno));
        return nullptr;
    }
    return std::unique_ptr<QivVideoClient>(new QivVideoClient(fd));
}

QivVideoClient::~QivVideoClient() noexcept {
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
}

bool QivVideoClient::ioctl_retry(unsigned long req, void* arg) const noexcept {
    if (fd_ < 0) {
        return false;
    }
    for (;;) {
        const int rc = ::ioctl(fd_, req, arg);
        if (rc == 0) {
            return true;
        }
        if (errno == EINTR) {
            continue;
        }
        return false;
    }
}

bool QivVideoClient::get_caps(QivVideoCaps& out_caps) const noexcept {
    std::memset(&out_caps, 0, sizeof(out_caps));
    if (!ioctl_retry(QIV_VIDEO_IOC_GET_CAPS, &out_caps)) {
        return false;
    }
    return out_caps.magic == QIV_VIDEO_MAGIC && out_caps.version == QIV_VIDEO_VERSION;
}

bool QivVideoClient::create_session(QivVideoCreateSessionIoctl& io) const noexcept {
    return ioctl_retry(QIV_VIDEO_IOC_CREATE_SESSION, &io);
}

bool QivVideoClient::destroy_session(uint32_t session_id) const noexcept {
    if (session_id == 0u) {
        return true;
    }
    return ioctl_retry(QIV_VIDEO_IOC_DESTROY_SESSION, &session_id);
}

bool QivVideoClient::submit(QivVideoSubmitIoctl& io) const noexcept {
    return ioctl_retry(QIV_VIDEO_IOC_SUBMIT, &io);
}

bool QivVideoClient::flush(QivVideoSubmitIoctl& io) const noexcept {
    return ioctl_retry(QIV_VIDEO_IOC_FLUSH, &io);
}

bool QivVideoClient::drain(QivVideoSubmitIoctl& io) const noexcept {
    return ioctl_retry(QIV_VIDEO_IOC_DRAIN, &io);
}

} // namespace qiv::codec2

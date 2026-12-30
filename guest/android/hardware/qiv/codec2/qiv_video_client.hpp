// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <qiv/abi/qiv_video_abi.h>

#include <cstdint>
#include <memory>

namespace qiv::codec2 {

// RAII client wrapper around /dev/qiv_video. Every session owns its own open file
// descriptor so closing a session or crashing the HAL triggers qiv_video_release()
// in the kernel and cleans up host D3D11/MF resources immediately.
class QivVideoClient {
public:
    static std::unique_ptr<QivVideoClient> open_default() noexcept;

    ~QivVideoClient() noexcept;

    QivVideoClient(const QivVideoClient&) = delete;
    QivVideoClient& operator=(const QivVideoClient&) = delete;
    QivVideoClient(QivVideoClient&&) = delete;
    QivVideoClient& operator=(QivVideoClient&&) = delete;

    [[nodiscard]] bool is_open() const noexcept { return fd_ >= 0; }

    [[nodiscard]] bool get_caps(QivVideoCaps& out_caps) const noexcept;
    [[nodiscard]] bool create_session(QivVideoCreateSessionIoctl& io) const noexcept;
    [[nodiscard]] bool destroy_session(uint32_t session_id) const noexcept;
    [[nodiscard]] bool submit(QivVideoSubmitIoctl& io) const noexcept;
    [[nodiscard]] bool flush(QivVideoSubmitIoctl& io) const noexcept;
    [[nodiscard]] bool drain(QivVideoSubmitIoctl& io) const noexcept;

private:
    explicit QivVideoClient(int fd) noexcept : fd_(fd) {}

    [[nodiscard]] bool ioctl_retry(unsigned long req, void* arg) const noexcept;

    int fd_ = -1;
};

} // namespace qiv::codec2

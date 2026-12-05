// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// QivPlayer AOSP 16 `adbd` Shared-Memory Transport Adapter
// --------------------------------------------------------
// Drops into AOSP `packages/modules/adb/daemon/transport_qiv_shmem.cpp` in Phase 4,
// replacing USB/TCP transport with direct `/dev/qiv_adb` 2 MiB SPSC shared-memory
// packet framing (24-byte ADB `amessage` + up to 1 MiB `MAX_PAYLOAD`) while preserving
// Android's `ro.adb.secure=1` RSA host-key authentication (`A_AUTH`) in `adbd`.

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

#include <atomic>
#include <memory>
#include <string>
#include <thread>

#include "qiv/abi/qiv_adb_abi.h"

#if defined(QIV_AOSP_ADBD_BUILD)
#include <android-base/logging.h>
#include <android-base/properties.h>
#include "adb.h"
#include "adb_io.h"
#include "transport.h"
#endif

namespace qiv::adbd {

constexpr const char* kQivAdbDevicePath = "/dev/qiv_adb";

namespace {

bool read_exact(int fd, void* dst, size_t len) noexcept {
    auto* out = static_cast<uint8_t*>(dst);
    size_t done = 0;
    while (done < len) {
        const ssize_t n = ::read(fd, out + done, len - done);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (n == 0) {
            // Host TCP bridge disconnected (clean session EOF).
            return false;
        }
        done += static_cast<size_t>(n);
    }
    return true;
}

bool write_exact(int fd, const void* src, size_t len) noexcept {
    const auto* in = static_cast<const uint8_t*>(src);
    size_t done = 0;
    while (done < len) {
        const ssize_t n = ::write(fd, in + done, len - done);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (n == 0) {
            return false;
        }
        done += static_cast<size_t>(n);
    }
    return true;
}

} // namespace

#if defined(QIV_AOSP_ADBD_BUILD)

class QivShmemConnection final : public BlockingConnection {
public:
    explicit QivShmemConnection(unique_fd fd) : fd_(std::move(fd)) {}

    ~QivShmemConnection() override { Close(); }

    bool Read(apacket* packet) override {
        QivAdbMessageHeader hdr{};
        if (!read_exact(fd_.get(), &hdr, sizeof(hdr))) {
            return false;
        }
        if (hdr.magic != (hdr.command ^ 0xFFFFFFFFu) ||
            hdr.data_length > QIV_ADB_MAX_PAYLOAD) {
            LOG(WARNING) << "qiv_adb: invalid header magic/length (" << hdr.data_length << ")";
            return false;
        }

        packet->msg.command = hdr.command;
        packet->msg.arg0 = hdr.arg0;
        packet->msg.arg1 = hdr.arg1;
        packet->msg.data_length = hdr.data_length;
        packet->msg.data_check = hdr.data_check;
        packet->msg.magic = hdr.magic;
        packet->payload.resize(hdr.data_length);

        if (hdr.data_length > 0 &&
            !read_exact(fd_.get(), packet->payload.data(), hdr.data_length)) {
            return false;
        }
        return true;
    }

    bool Write(apacket* packet) override {
        if (packet->payload.size() > QIV_ADB_MAX_PAYLOAD) {
            return false;
        }
        QivAdbMessageHeader hdr{};
        hdr.command = packet->msg.command;
        hdr.arg0 = packet->msg.arg0;
        hdr.arg1 = packet->msg.arg1;
        hdr.data_length = static_cast<uint32_t>(packet->payload.size());
        hdr.data_check = packet->msg.data_check;
        hdr.magic = packet->msg.command ^ 0xFFFFFFFFu;

        if (!write_exact(fd_.get(), &hdr, sizeof(hdr))) {
            return false;
        }
        if (hdr.data_length > 0 &&
            !write_exact(fd_.get(), packet->payload.data(), hdr.data_length)) {
            return false;
        }
        return true;
    }

    void Close() override {
        fd_.reset();
    }

    void Reset() override {
        Close();
    }

private:
    unique_fd fd_;
};

void init_qiv_shmem_transport() {
    // Preserve Android's RSA ADB authentication whenever ro.adb.secure=1.
    const bool adb_secure = android::base::GetBoolProperty("ro.adb.secure", true);
    LOG(INFO) << "qiv_adb: starting AOSP shmem transport on " << kQivAdbDevicePath
              << " (ro.adb.secure=" << (adb_secure ? 1 : 0) << ")";

    std::thread([] {
        for (;;) {
            unique_fd fd(::open(kQivAdbDevicePath, O_RDWR | O_CLOEXEC));
            if (fd.get() < 0) {
                if (errno == ENOENT || errno == ENODEV) {
                    LOG(INFO) << "qiv_adb: device absent; exiting shmem transport thread";
                    return;
                }
                ::usleep(100000);
                continue;
            }

            // Register BlockingConnection with AOSP adbd core; adbd handles A_CNXN,
            // A_AUTH (RSA verification when ro.adb.secure=1), and stream multiplexing.
            auto conn = std::make_unique<QivShmemConnection>(std::move(fd));
            register_transport(new atransport(kTransportLocal, std::move(conn)));

            // Wait for next host session cycle after transport teardown.
            ::usleep(100000);
        }
    }).detach();
}

#endif // QIV_AOSP_ADBD_BUILD

} // namespace qiv::adbd

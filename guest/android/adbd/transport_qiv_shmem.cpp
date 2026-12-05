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
#include <poll.h>
#include <stdint.h>
#include <string.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <atomic>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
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

bool read_exact_cancelable(int fd, int cancel_efd, void* dst, size_t len) noexcept {
    auto* out = static_cast<uint8_t*>(dst);
    size_t done = 0;
    while (done < len) {
        struct pollfd pfds[2];
        pfds[0].fd = fd;
        pfds[0].events = POLLIN;
        pfds[0].revents = 0;
        pfds[1].fd = cancel_efd;
        pfds[1].events = POLLIN;
        pfds[1].revents = 0;

        const int prc = ::poll(pfds, 2, -1);
        if (prc < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if ((pfds[1].revents & (POLLIN | POLLERR | POLLNVAL)) != 0) {
            return false; // Close()/Reset() signaled cancel_efd.
        }
        if ((pfds[0].revents & (POLLERR | POLLNVAL)) != 0) {
            return false;
        }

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
    QivShmemConnection(unique_fd fd, unique_fd cancel_efd, std::function<void()> on_closed)
        : fd_(std::move(fd)),
          cancel_efd_(std::move(cancel_efd)),
          on_closed_(std::move(on_closed)) {}

    ~QivShmemConnection() override {
        Close();
        // Close fd_ only on destruction after adbd has joined its reader/writer threads.
        fd_.reset();
        cancel_efd_.reset();
        if (on_closed_) {
            on_closed_();
        }
    }

    bool Read(apacket* packet) override {
        if (closed_.load(std::memory_order_acquire)) {
            return false;
        }
        QivAdbMessageHeader hdr{};
        if (!read_exact_cancelable(fd_.get(), cancel_efd_.get(), &hdr, sizeof(hdr))) {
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
            !read_exact_cancelable(fd_.get(), cancel_efd_.get(),
                                   packet->payload.data(), hdr.data_length)) {
            return false;
        }
        return true;
    }

    bool Write(apacket* packet) override {
        if (closed_.load(std::memory_order_acquire) ||
            packet->payload.size() > QIV_ADB_MAX_PAYLOAD) {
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
        if (!closed_.exchange(true, std::memory_order_acq_rel)) {
            const uint64_t wake = 1;
            if (cancel_efd_.get() >= 0) {
                (void)::write(cancel_efd_.get(), &wake, sizeof(wake));
            }
        }
    }

    void Reset() override {
        Close();
    }

private:
    unique_fd fd_;
    unique_fd cancel_efd_;
    std::atomic<bool> closed_{false};
    std::function<void()> on_closed_;
};

void init_qiv_shmem_transport() {
    // Preserve Android's RSA ADB authentication whenever ro.adb.secure=1.
    const bool adb_secure = android::base::GetBoolProperty("ro.adb.secure", true);
    LOG(INFO) << "qiv_adb: starting AOSP shmem transport on " << kQivAdbDevicePath
              << " (ro.adb.secure=" << (adb_secure ? 1 : 0) << ")";

    struct TransportGate {
        std::mutex mu;
        std::condition_variable cv;
        bool active = false;
    };
    auto gate = std::make_shared<TransportGate>();

    std::thread([gate] {
        for (;;) {
            {
                std::unique_lock lock(gate->mu);
                gate->cv.wait(lock, [&]() { return !gate->active; });
            }

            unique_fd fd(::open(kQivAdbDevicePath, O_RDWR | O_CLOEXEC));
            if (fd.get() < 0) {
                if (errno == ENOENT || errno == ENODEV) {
                    LOG(INFO) << "qiv_adb: device absent; exiting shmem transport thread";
                    return;
                }
                ::usleep(100000);
                continue;
            }

            unique_fd cancel_efd(::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC));
            if (cancel_efd.get() < 0) {
                ::usleep(100000);
                continue;
            }

            {
                std::lock_guard lock(gate->mu);
                gate->active = true;
            }

            // Register BlockingConnection with AOSP adbd core; adbd handles A_CNXN,
            // A_AUTH (RSA verification when ro.adb.secure=1), and stream multiplexing.
            auto conn = std::make_unique<QivShmemConnection>(
                std::move(fd),
                std::move(cancel_efd),
                [gate]() {
                    {
                        std::lock_guard lock(gate->mu);
                        gate->active = false;
                    }
                    gate->cv.notify_one();
                });
            register_transport(new atransport(kTransportLocal, std::move(conn)));
        }
    }).detach();
}

#endif // QIV_AOSP_ADBD_BUILD

} // namespace qiv::adbd

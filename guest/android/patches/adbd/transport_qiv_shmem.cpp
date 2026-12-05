// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// AOSP adbd shared-memory transport over /dev/qiv_adb (zero virtual NIC required).
// Bridges host 127.0.0.1:5555 QivAdbBridge <-> guest adbd with 1 MiB payload packets
// and clean reconnect state reset after host TCP disconnect (Review Focus #3).

#include "qiv_adb_framing.hpp"

#include "adb.h"
#include "transport.h"

#include <android-base/logging.h>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <memory>
#include <thread>
#include <vector>

namespace {

constexpr const char* kQivAdbDevice = "/dev/qiv_adb";

bool write_all(int fd, const uint8_t* data, size_t len) {
    size_t sent = 0u;
    while (sent < len) {
        const ssize_t n = TEMP_FAILURE_RETRY(write(fd, data + sent, len - sent));
        if (n <= 0) {
            return false;
        }
        sent += static_cast<size_t>(n);
    }
    return true;
}

class QivShmemConnection final : public BlockingConnection {
public:
    explicit QivShmemConnection(int fd) : fd_(fd) {}

    ~QivShmemConnection() override {
        Close();
    }

    bool Read(apacket* packet) override {
        if (packet == nullptr || fd_ < 0) {
            return false;
        }
        while (pending_.empty()) {
            uint8_t chunk[65536];
            const ssize_t n = TEMP_FAILURE_RETRY(read(fd_, chunk, sizeof(chunk)));
            if (n <= 0) {
                framer_.reset();
                return false;
            }
            if (framer_.feed(chunk, static_cast<size_t>(n), pending_) != qiv::adbd::FeedStatus::Ok) {
                framer_.reset();
                return false;
            }
        }
        auto front = std::move(pending_.front());
        pending_.erase(pending_.begin());
        packet->msg.command = front.header.command;
        packet->msg.arg0 = front.header.arg0;
        packet->msg.arg1 = front.header.arg1;
        packet->msg.data_length = front.header.data_length;
        packet->msg.data_check = front.header.data_check;
        packet->msg.magic = front.header.magic;
        packet->payload.assign(
            reinterpret_cast<const char*>(front.payload.data()),
            reinterpret_cast<const char*>(front.payload.data() + front.payload.size()));
        return true;
    }

    bool Write(apacket* packet) override {
        if (packet == nullptr || fd_ < 0 || packet->payload.size() > QIV_ADB_MAX_PAYLOAD) {
            return false;
        }
        QivAdbMessageHeader hdr{};
        hdr.command = packet->msg.command;
        hdr.arg0 = packet->msg.arg0;
        hdr.arg1 = packet->msg.arg1;
        hdr.data_length = static_cast<uint32_t>(packet->payload.size());
        hdr.data_check = packet->msg.data_check;
        hdr.magic = hdr.command ^ 0xFFFFFFFFu;
        if (!write_all(fd_, reinterpret_cast<const uint8_t*>(&hdr), sizeof(hdr))) {
            return false;
        }
        if (!packet->payload.empty()) {
            return write_all(
                fd_,
                reinterpret_cast<const uint8_t*>(packet->payload.data()),
                packet->payload.size());
        }
        return true;
    }

    void Close() override {
        const int fd = fd_.exchange(-1);
        if (fd >= 0) {
            close(fd);
        }
        framer_.reset();
        pending_.clear();
    }

    void Reset() override {
        framer_.reset();
        pending_.clear();
    }

private:
    std::atomic<int> fd_{-1};
    qiv::adbd::QivAdbFramer framer_;
    std::vector<qiv::adbd::AdbPacket> pending_;
};

void qiv_shmem_transport_thread() {
    while (true) {
        const int fd = TEMP_FAILURE_RETRY(open(kQivAdbDevice, O_RDWR | O_CLOEXEC));
        if (fd < 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            continue;
        }
        LOG(INFO) << "QivPlayer adbd: attached /dev/qiv_adb shmem transport";
        auto conn = std::make_unique<QivShmemConnection>(fd);
        register_transport(std::move(conn), "qiv-shmem", "127.0.0.1:5555", true);
        // Wait while transport stays active; if host disconnects, loop re-opens /dev/qiv_adb cleanly.
        while (fcntl(fd, F_GETFD) != -1) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }
}

} // namespace

void init_qiv_shmem_transport() {
    std::thread(qiv_shmem_transport_thread).detach();
}

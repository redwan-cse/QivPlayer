// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// AOSP 16 QPR2 adbd shared-memory transport over /dev/qiv_adb (zero virtual NIC required).
// Bridges host 127.0.0.1:5555 QivAdbBridge <-> guest adbd with 1 MiB payload packets
// and clean reconnect state reset after host TCP disconnect (Review Focus #3).

#include "qiv_adb_framing.hpp"

#include "adb.h"
#include "transport.h"

#include <android-base/logging.h>
#include <fcntl.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <future>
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
    QivShmemConnection(int fd, std::promise<void> destruction_notifier)
        : fd_(fd), destruction_notifier_(std::move(destruction_notifier)) {}

    ~QivShmemConnection() override {
        Close();
        if (!notified_.exchange(true)) {
            destruction_notifier_.set_value();
        }
    }

    bool Read(apacket* packet) override {
        if (packet == nullptr || fd_.load() < 0) {
            return false;
        }
        while (pending_.empty()) {
            uint8_t chunk[65536];
            const int cur_fd = fd_.load();
            if (cur_fd < 0) {
                return false;
            }
            const ssize_t n = TEMP_FAILURE_RETRY(read(cur_fd, chunk, sizeof(chunk)));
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
        const int cur_fd = fd_.load();
        if (packet == nullptr || cur_fd < 0 || packet->payload.size() > QIV_ADB_MAX_PAYLOAD) {
            return false;
        }
        QivAdbMessageHeader hdr{};
        hdr.command = packet->msg.command;
        hdr.arg0 = packet->msg.arg0;
        hdr.arg1 = packet->msg.arg1;
        hdr.data_length = static_cast<uint32_t>(packet->payload.size());
        hdr.data_check = packet->msg.data_check;
        hdr.magic = hdr.command ^ 0xFFFFFFFFu;
        if (!write_all(cur_fd, reinterpret_cast<const uint8_t*>(&hdr), sizeof(hdr))) {
            return false;
        }
        if (!packet->payload.empty()) {
            return write_all(
                cur_fd,
                reinterpret_cast<const uint8_t*>(packet->payload.data()),
                packet->payload.size());
        }
        return true;
    }

    bool DoTlsHandshake(RSA*, std::string*) override {
        return false;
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
        Close();
    }

private:
    std::atomic<int> fd_{-1};
    std::atomic<bool> notified_{false};
    std::promise<void> destruction_notifier_;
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
        std::promise<void> destruction_notifier;
        std::future<void> future = destruction_notifier.get_future();
        auto* transport = new atransport(kTransportLocal);
        transport->serial = "qiv-shmem";
        transport->SetConnection(std::make_unique<BlockingConnectionAdapter>(
            std::make_unique<QivShmemConnection>(fd, std::move(destruction_notifier))));
        register_transport(transport);
        future.wait();
    }
}

} // namespace

void init_qiv_shmem_transport() {
    std::thread(qiv_shmem_transport_thread).detach();
}

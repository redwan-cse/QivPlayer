// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <WinSock2.h>
#include <WS2tcpip.h>

#include <qiv/abi/qiv_adb_abi.h>
#include <qiv/abi/qiv_ring.h>
#include "vmm/qiv_bus.hpp"

#include <atomic>
#include <cstdint>
#include <expected>
#include <memory>
#include <string>
#include <thread>

namespace qiv::devices {

struct QivAdbConfig {
    uint16_t port = QIV_ADB_DEFAULT_PORT; // 0 = ephemeral loopback port (tests)
};

class QivAdbBridge {
public:
    ~QivAdbBridge();

    QivAdbBridge(const QivAdbBridge&) = delete;
    QivAdbBridge& operator=(const QivAdbBridge&) = delete;
    QivAdbBridge(QivAdbBridge&&) = delete;
    QivAdbBridge& operator=(QivAdbBridge&&) = delete;

    [[nodiscard]] static std::expected<std::unique_ptr<QivAdbBridge>, std::string> create(
        qiv::vmm::QivBus& bus,
        const QivAdbConfig& cfg = {});

    void start();
    void stop();

    [[nodiscard]] uint16_t bound_port() const noexcept { return bound_port_; }
    [[nodiscard]] uint32_t bound_ipv4_host_order() const noexcept { return bound_ipv4_host_order_; }
    [[nodiscard]] uint32_t slot() const noexcept { return alloc_.slot; }
    [[nodiscard]] uint32_t gsi() const noexcept { return alloc_.gsi; }
    [[nodiscard]] uint8_t* ring_host_ptr() const noexcept { return alloc_.ring_host_ptr; }
    [[nodiscard]] uint8_t* aux_host_ptr() const noexcept { return alloc_.aux_host_ptr; }
    [[nodiscard]] HANDLE doorbell_event() const noexcept { return alloc_.doorbell_event; }

private:
    QivAdbBridge() = default;

    void worker_loop() noexcept;

    qiv::vmm::QivBus* bus_ = nullptr;
    qiv::vmm::QivBusAllocation alloc_{};

    bool wsa_initialized_ = false;
    SOCKET listen_sock_ = INVALID_SOCKET;
    WSAEVENT listen_event_ = WSA_INVALID_EVENT;
    WSAEVENT client_event_ = WSA_INVALID_EVENT;
    HANDLE stop_event_ = nullptr;

    uint16_t bound_port_ = 0;
    uint32_t bound_ipv4_host_order_ = 0;

    std::atomic<bool> stop_flag_{false};
    bool started_ = false;
    std::thread worker_thread_;
};

} // namespace qiv::devices

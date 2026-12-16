// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <WinSock2.h>
#include <WS2tcpip.h>

#include <qiv/abi/qiv_adb_abi.h>
#include <qiv/abi/qiv_ring.h>
#include "vmm/qiv_bus.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <thread>

namespace qiv::devices {

struct QivAdbConfig {
    uint16_t port = QIV_ADB_DEFAULT_PORT; // 0 = ephemeral loopback port (tests)
};

// Pure ADB client authentication & slot-replacement policy (S4.5 / #20).
// Only the guest's adbd can authenticate a client (by sending CNXN on the guest->host ring);
// QivShmemConnection::DoTlsHandshake() unconditionally returns false, so STLS never encrypts
// this transport. Before guest CNXN, only CNXN and AUTH are permitted from the client.
struct AdbClientPolicy {
    using TimePoint = std::chrono::steady_clock::time_point;
    static constexpr auto kUnauthenticatedGrace = std::chrono::seconds(5);

    bool authenticated = false;
    TimePoint connected_at{};

    // Client -> guest command check. False means drop the client immediately.
    [[nodiscard]] constexpr bool client_may_send(uint32_t command) const noexcept {
        return authenticated || command == QIV_ADB_CMD_CNXN || command == QIV_ADB_CMD_AUTH;
    }

    // Guest -> client header observation.
    constexpr void guest_sent(uint32_t command) noexcept {
        if (command == QIV_ADB_CMD_CNXN) {
            authenticated = true;
        }
    }

    // True iff a newly accepted TCP client may replace this active client.
    [[nodiscard]] bool may_be_replaced(TimePoint now) const noexcept {
        return !authenticated && now >= connected_at && (now - connected_at) >= kUnauthenticatedGrace;
    }
};

class QivAdbBridge {
public:
    ~QivAdbBridge();

    QivAdbBridge(const QivAdbBridge&) = delete;
    QivAdbBridge& operator=(const QivAdbBridge&) = delete;
    QivAdbBridge(QivAdbBridge&&) = delete;
    QivAdbBridge& operator=(QivAdbBridge&&) = delete;

    using ClockFn = std::function<std::chrono::steady_clock::time_point()>;

    [[nodiscard]] static std::expected<std::unique_ptr<QivAdbBridge>, std::string> create(
        qiv::vmm::QivBus& bus,
        const QivAdbConfig& cfg = {});

    // Hardware-independent in-memory constructor for deterministic unit testing of ADB slot policy.
    [[nodiscard]] static std::expected<std::unique_ptr<QivAdbBridge>, std::string> create_for_test(
        std::span<uint8_t> ring_mem,
        std::span<uint8_t> aux_mem,
        const QivAdbConfig& cfg = {},
        ClockFn clock_fn = {});

    void start();
    void stop();

    [[nodiscard]] uint16_t bound_port() const noexcept { return bound_port_; }
    [[nodiscard]] uint32_t bound_ipv4_host_order() const noexcept { return bound_ipv4_host_order_; }
    [[nodiscard]] uint32_t slot() const noexcept { return alloc_.slot; }
    [[nodiscard]] uint32_t gsi() const noexcept { return alloc_.gsi; }
    [[nodiscard]] uint8_t* ring_host_ptr() const noexcept { return alloc_.ring_host_ptr; }
    [[nodiscard]] uint8_t* aux_host_ptr() const noexcept { return alloc_.aux_host_ptr; }
    [[nodiscard]] HANDLE doorbell_event() const noexcept { return alloc_.doorbell_event; }
    // True after an unhandled worker exception cleanly shuts down this device without
    // terminating the VMM. A failed device remains down until VM restart (S4.6 / #20).
    [[nodiscard]] bool is_failed() const noexcept {
        return failed_.load(std::memory_order_acquire);
    }
#if defined(QIV_ENABLE_TEST_HOOKS)
    void set_worker_fault_for_test(bool throw_bad_alloc) noexcept {
        fault_inject_bad_alloc_.store(throw_bad_alloc, std::memory_order_release);
        if (throw_bad_alloc && alloc_.doorbell_event != nullptr) {
            SetEvent(alloc_.doorbell_event);
        }
    }
#endif

private:
    QivAdbBridge() = default;

    [[nodiscard]] std::expected<void, std::string> init_loopback_socket_and_rings(const QivAdbConfig& cfg);
    [[nodiscard]] std::chrono::steady_clock::time_point clock_now() const {
        return clock_fn_ ? clock_fn_() : std::chrono::steady_clock::now();
    }
#if defined(QIV_ENABLE_TEST_HOOKS)
    void maybe_inject_worker_fault();
#endif
    void worker_entry() noexcept;
    void worker_loop();
    void fail_device(const char* why) noexcept;

    qiv::vmm::QivBus* bus_ = nullptr;
    qiv::vmm::QivBusAllocation alloc_{};
    HANDLE owned_doorbell_event_ = nullptr;
    ClockFn clock_fn_;

    bool wsa_initialized_ = false;
    SOCKET listen_sock_ = INVALID_SOCKET;
    SOCKET active_client_ = INVALID_SOCKET;
    WSAEVENT listen_event_ = WSA_INVALID_EVENT;
    WSAEVENT client_event_ = WSA_INVALID_EVENT;
    HANDLE stop_event_ = nullptr;

    uint16_t bound_port_ = 0;
    uint32_t bound_ipv4_host_order_ = 0;

    std::atomic<bool> stop_flag_{false};
    std::atomic<bool> failed_{false};
#if defined(QIV_ENABLE_TEST_HOOKS)
    std::atomic<bool> fault_inject_bad_alloc_{false};
#endif
    bool started_ = false;
    std::thread worker_thread_;
};

} // namespace qiv::devices

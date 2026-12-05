#include <catch2/catch_test_macros.hpp>

#include <qiv/abi/qiv_adb_abi.h>
#include <qiv/abi/qiv_ring.h>
#include "devices/qiv_adb.hpp"
#include "vmm/ioapic.hpp"
#include "vmm/qiv_bus.hpp"
#include "vmm/whpx_partition.hpp"

#include <WinSock2.h>
#include <WS2tcpip.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace {

QivAdbMessageHeader make_adb_hdr(uint32_t cmd, uint32_t arg0, uint32_t arg1, const std::vector<uint8_t>& payload) {
    QivAdbMessageHeader h{};
    h.command = cmd;
    h.arg0 = arg0;
    h.arg1 = arg1;
    h.data_length = static_cast<uint32_t>(payload.size());
    uint32_t sum = 0;
    for (uint8_t b : payload) {
        sum += b;
    }
    h.data_check = sum;
    h.magic = cmd ^ 0xFFFFFFFFu;
    return h;
}

bool send_all(SOCKET s, const void* data, size_t len) {
    const auto* p = static_cast<const char*>(data);
    size_t sent = 0;
    while (sent < len) {
        const int n = send(s, p + sent, static_cast<int>(len - sent), 0);
        if (n <= 0) {
            return false;
        }
        sent += static_cast<size_t>(n);
    }
    return true;
}

bool recv_all(SOCKET s, void* data, size_t len) {
    auto* p = static_cast<char*>(data);
    size_t got = 0;
    while (got < len) {
        const int n = recv(s, p + got, static_cast<int>(len - got), 0);
        if (n <= 0) {
            return false;
        }
        got += static_cast<size_t>(n);
    }
    return true;
}

SOCKET connect_loopback(uint16_t port) {
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) {
        return INVALID_SOCKET;
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(port);
    if (connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        closesocket(s);
        return INVALID_SOCKET;
    }
    DWORD tv = 5000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
    return s;
}

} // namespace

TEST_CASE("QivAdbBridge binds strictly to 127.0.0.1, splices 1 MiB frames, and handles disconnect/reconnect/corrupt headers", "[devices][adb]") {
    auto part_res = qiv::vmm::WhpxPartition::create({.vcpu_count = 2});
    REQUIRE(part_res.has_value());
    auto part = std::move(*part_res);

    std::atomic<int> irq_count{0};
    qiv::vmm::VirtualIoApic ioapic([&](uint32_t, uint32_t, bool, bool) {
        irq_count.fetch_add(1, std::memory_order_relaxed);
    });
    // Unmask GSI 10 (slot 0).
    ioapic.write_mmio(0x00, 0x10u + 10u * 2u);
    ioapic.write_mmio(0x10, 0x4Au);
    ioapic.write_mmio(0x00, 0x10u + 10u * 2u + 1u);
    ioapic.write_mmio(0x10, 0u);

    auto bus_res = qiv::vmm::QivBus::create(part, &ioapic);
    REQUIRE(bus_res.has_value());
    auto qbus = std::move(*bus_res);

    auto adb_res = qiv::devices::QivAdbBridge::create(qbus, {.port = 0});
    INFO((adb_res.has_value() ? std::string("OK") : adb_res.error()));
    REQUIRE(adb_res.has_value());
    auto adb = std::move(*adb_res);

    // Review Focus #4: strictly bound to 127.0.0.1 (INADDR_LOOPBACK).
    REQUIRE(adb->bound_ipv4_host_order() == INADDR_LOOPBACK);
    REQUIRE(adb->bound_port() != 0u);

    auto* ctrl = reinterpret_cast<QivAdbControlPage*>(adb->aux_host_ptr());
    REQUIRE(ctrl->magic == QIV_ADB_MAGIC);
    REQUIRE(ctrl->version == QIV_ADB_VERSION);

    auto tx_ring = qiv::abi::SpscRingView::attach(
        adb->ring_host_ptr() + QIV_ADB_TX_RING_OFFSET,
        sizeof(QivRingHeader) + QIV_ADB_RING_CAPACITY);
    auto rx_ring = qiv::abi::SpscRingView::attach(
        adb->ring_host_ptr() + QIV_ADB_RX_RING_OFFSET,
        sizeof(QivRingHeader) + QIV_ADB_RING_CAPACITY);
    REQUIRE(tx_ring.has_value());
    REQUIRE(rx_ring.has_value());

    adb->start();

    // 1. Connect loopback TCP client and stream a full 1 MiB ADB frame both ways.
    SOCKET client = connect_loopback(adb->bound_port());
    REQUIRE(client != INVALID_SOCKET);

    // Wait for host_connected == 1 and session_id >= 1.
    for (int i = 0; i < 200 && std::atomic_ref<uint32_t>(ctrl->host_connected).load() == 0; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    REQUIRE(std::atomic_ref<uint32_t>(ctrl->host_connected).load() == 1u);
    const uint32_t sess1 = std::atomic_ref<uint32_t>(ctrl->host_session_id).load();
    REQUIRE(sess1 >= 1u);

    std::vector<uint8_t> big_payload(QIV_ADB_MAX_PAYLOAD);
    for (size_t i = 0; i < big_payload.size(); ++i) {
        big_payload[i] = static_cast<uint8_t>((i * 131u + 7u) & 0xFFu);
    }
    const QivAdbMessageHeader big_hdr = make_adb_hdr(QIV_ADB_CMD_WRTE, 1, 2, big_payload);
    const size_t total_frame = sizeof(big_hdr) + big_payload.size();

    // Simulated guest echo thread: reads total_frame from rx_ring, writes it back to tx_ring.
    std::vector<uint8_t> guest_captured(total_frame);
    std::thread guest_echo([&]() {
        size_t got = 0;
        while (got < total_frame) {
            const size_t n = rx_ring->pop(std::span<std::byte>(
                reinterpret_cast<std::byte*>(guest_captured.data() + got),
                total_frame - got));
            if (n > 0) {
                got += n;
                if (std::atomic_ref<uint32_t>(rx_ring->header()->host_sleeping).load(std::memory_order_acquire) != 0) {
                    SetEvent(adb->doorbell_event());
                }
            } else {
                std::this_thread::yield();
            }
        }
        size_t sent = 0;
        while (sent < total_frame) {
            const size_t chunk = std::min<size_t>(65536, total_frame - sent);
            bool ring_db = false;
            if (tx_ring->push(
                    std::span<const std::byte>(
                        reinterpret_cast<const std::byte*>(guest_captured.data() + sent), chunk),
                    ring_db)) {
                sent += chunk;
                if (ring_db) {
                    SetEvent(adb->doorbell_event());
                }
            } else {
                std::this_thread::yield();
            }
        }
    });

    REQUIRE(send_all(client, &big_hdr, sizeof(big_hdr)));
    REQUIRE(send_all(client, big_payload.data(), big_payload.size()));

    QivAdbMessageHeader reply_hdr{};
    std::vector<uint8_t> reply_payload(QIV_ADB_MAX_PAYLOAD);
    REQUIRE(recv_all(client, &reply_hdr, sizeof(reply_hdr)));
    REQUIRE(recv_all(client, reply_payload.data(), reply_payload.size()));
    guest_echo.join();

    REQUIRE(std::memcmp(&reply_hdr, &big_hdr, sizeof(big_hdr)) == 0);
    REQUIRE(reply_payload == big_payload);
    REQUIRE(irq_count.load() > 0);

    // 2. Review Focus #3: Abrupt disconnect drops host_connected=0; reconnect increments session_id.
    closesocket(client);
    for (int i = 0; i < 200 && std::atomic_ref<uint32_t>(ctrl->host_connected).load() != 0; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    REQUIRE(std::atomic_ref<uint32_t>(ctrl->host_connected).load() == 0u);

    // 3. Reconnect with malformed ADB header (bad magic) must be rejected/closed cleanly.
    SOCKET bad_client = connect_loopback(adb->bound_port());
    REQUIRE(bad_client != INVALID_SOCKET);
    for (int i = 0; i < 200 && std::atomic_ref<uint32_t>(ctrl->host_session_id).load() == sess1; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    REQUIRE(std::atomic_ref<uint32_t>(ctrl->host_session_id).load() == sess1 + 1u);

    QivAdbMessageHeader bad_hdr{};
    bad_hdr.command = QIV_ADB_CMD_CNXN;
    bad_hdr.magic = 0xDEADBEEFu; // Invalid magic (!= command ^ 0xFFFFFFFF)
    REQUIRE(send_all(bad_client, &bad_hdr, sizeof(bad_hdr)));

    char dummy = 0;
    REQUIRE(recv(bad_client, &dummy, 1, 0) <= 0); // Host closed connection
    closesocket(bad_client);

    for (int i = 0; i < 200 && std::atomic_ref<uint32_t>(ctrl->host_connected).load() != 0; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    REQUIRE(std::atomic_ref<uint32_t>(ctrl->host_connected).load() == 0u);

    // 4. Clean stop within < 250 ms.
    const auto t0 = std::chrono::steady_clock::now();
    adb->stop();
    const double stop_ms = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - t0).count();
    REQUIRE(stop_ms < 250.0);
}

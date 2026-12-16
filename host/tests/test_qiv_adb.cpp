#include <catch2/catch_test_macros.hpp>

#include <qiv/abi/qiv_adb_abi.h>
#include <qiv/abi/qiv_ring.h>
#include "devices/qiv_adb.hpp"
#include "devices/qiv_net.hpp"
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

TEST_CASE("QivAdbBridge binds strictly to 127.0.0.1, splices 1 MiB frames, and handles disconnect/reconnect/corrupt headers", "[devices][adb][hw]") {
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

    // Complete guest-authenticated CNXN handshake (S4.5 / #20) before streaming WRTE/OKAY frames.
    {
        const std::vector<uint8_t> cnxn_banner = {'d', 'e', 'v', 'i', 'c', 'e', ':', ':'};
        const QivAdbMessageHeader guest_cnxn = make_adb_hdr(
            QIV_ADB_CMD_CNXN, QIV_ADB_PROTOCOL_VERSION, QIV_ADB_MAX_PAYLOAD, cnxn_banner);
        bool wake = false;
        REQUIRE(tx_ring->push(std::as_bytes(std::span(&guest_cnxn, 1)), wake));
        REQUIRE(tx_ring->push(std::as_bytes(std::span(cnxn_banner)), wake));
        SetEvent(adb->doorbell_event());

        QivAdbMessageHeader rx_cnxn{};
        std::vector<uint8_t> rx_banner(cnxn_banner.size());
        REQUIRE(recv_all(client, &rx_cnxn, sizeof(rx_cnxn)));
        REQUIRE(recv_all(client, rx_banner.data(), rx_banner.size()));
        REQUIRE(rx_cnxn.command == QIV_ADB_CMD_CNXN);
    }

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

    // 1b. Concurrent intrusive TCP probe (e.g. adb emulator-5554 scanner) MUST be rejected
    // without disrupting the active client or bumping host_session_id.
    {
        SOCKET rogue = connect_loopback(adb->bound_port());
        REQUIRE(rogue != INVALID_SOCKET);
        char probe_buf = 0;
        REQUIRE(recv(rogue, &probe_buf, 1, 0) <= 0);
        closesocket(rogue);

        REQUIRE(std::atomic_ref<uint32_t>(ctrl->host_connected).load() == 1u);
        REQUIRE(std::atomic_ref<uint32_t>(ctrl->host_session_id).load() == sess1);

        // Active client must still exchange a valid frame cleanly.
        const std::vector<uint8_t> ping_payload = {'o', 'k'};
        const QivAdbMessageHeader ping_hdr = make_adb_hdr(QIV_ADB_CMD_OKAY, 7, 8, ping_payload);
        REQUIRE(send_all(client, &ping_hdr, sizeof(ping_hdr)));
        REQUIRE(send_all(client, ping_payload.data(), ping_payload.size()));

        std::vector<uint8_t> got_buf(sizeof(ping_hdr) + ping_payload.size());
        size_t got = 0;
        for (int i = 0; i < 400 && got < got_buf.size(); ++i) {
            got += rx_ring->pop(std::span<std::byte>(
                reinterpret_cast<std::byte*>(got_buf.data() + got), got_buf.size() - got));
            if (got < got_buf.size()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
        }
        REQUIRE(got == got_buf.size());
        REQUIRE(std::memcmp(got_buf.data(), &ping_hdr, sizeof(ping_hdr)) == 0);
    }

    // 2. Review Focus #3: Abrupt disconnect with unread rx_ring bytes drops host_connected=0;
    // reconnect increments session_id and advances session_rx_start past unread stale bytes.
    const std::vector<uint8_t> stale_payload = {'s', 't', 'a', 'l', 'e'};
    const QivAdbMessageHeader stale_hdr = make_adb_hdr(QIV_ADB_CMD_WRTE, 9, 10, stale_payload);
    REQUIRE(send_all(client, &stale_hdr, sizeof(stale_hdr)));
    REQUIRE(send_all(client, stale_payload.data(), stale_payload.size()));
    for (int i = 0; i < 200 && rx_ring->readable_bytes() < sizeof(stale_hdr) + stale_payload.size(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    const uint32_t stale_end_idx =
        std::atomic_ref<uint32_t>(rx_ring->header()->write_idx).load(std::memory_order_acquire);
    REQUIRE(rx_ring->readable_bytes() == sizeof(stale_hdr) + stale_payload.size());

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
    REQUIRE(std::atomic_ref<uint32_t>(ctrl->session_rx_start).load(std::memory_order_acquire) == stale_end_idx);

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

    // 3b. An unauthenticated CNXN-only probe is replaced by an explicit reconnect once the 5 s grace elapses (S4.5).
    {
        SOCKET idle_probe = connect_loopback(adb->bound_port());
        REQUIRE(idle_probe != INVALID_SOCKET);
        const std::vector<uint8_t> cnxn_banner = {'h', 'o', 's', 't', ':', ':'};
        const QivAdbMessageHeader cnxn_hdr = make_adb_hdr(
            QIV_ADB_CMD_CNXN, QIV_ADB_PROTOCOL_VERSION, QIV_ADB_MAX_PAYLOAD, cnxn_banner);
        REQUIRE(send_all(idle_probe, &cnxn_hdr, sizeof(cnxn_hdr)));
        REQUIRE(send_all(idle_probe, cnxn_banner.data(), cnxn_banner.size()));
        const uint32_t probe_sid = sess1 + 2u;
        for (int i = 0; i < 200 && std::atomic_ref<uint32_t>(ctrl->host_session_id).load() < probe_sid; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        REQUIRE(std::atomic_ref<uint32_t>(ctrl->host_session_id).load() == probe_sid);

        // Wait past the 5 s unauthenticated grace window so explicit_client replaces idle_probe.
        std::this_thread::sleep_for(std::chrono::milliseconds(5100));

        SOCKET explicit_client = connect_loopback(adb->bound_port());
        REQUIRE(explicit_client != INVALID_SOCKET);
        for (int i = 0; i < 200 && std::atomic_ref<uint32_t>(ctrl->host_session_id).load() == probe_sid; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        REQUIRE(std::atomic_ref<uint32_t>(ctrl->host_session_id).load() == probe_sid + 1u);
        char eof_ch = 0;
        REQUIRE(recv(idle_probe, &eof_ch, 1, 0) <= 0);
        closesocket(idle_probe);
        closesocket(explicit_client);
        for (int i = 0; i < 200 && std::atomic_ref<uint32_t>(ctrl->host_connected).load() != 0; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        REQUIRE(std::atomic_ref<uint32_t>(ctrl->host_connected).load() == 0u);
    }

    // 4. Clean stop within < 250 ms.
    const auto t0 = std::chrono::steady_clock::now();
    adb->stop();
    const double stop_ms = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - t0).count();
    REQUIRE(stop_ms < 250.0);
}

TEST_CASE("QivAdbBridge rebinds the exact same loopback port immediately after shutdown with an active client", "[devices][adb][restart][hw]") {
    WSADATA wsa_guard{};
    REQUIRE(WSAStartup(MAKEWORD(2, 2), &wsa_guard) == 0);
    struct WsaCleanup { ~WsaCleanup() { WSACleanup(); } } wsa_cleanup;

    auto part_res = qiv::vmm::WhpxPartition::create({.vcpu_count = 1});
    REQUIRE(part_res.has_value());
    auto part = std::move(*part_res);
    qiv::vmm::VirtualIoApic ioapic([](uint32_t, uint32_t, bool, bool) {});
    auto bus_res = qiv::vmm::QivBus::create(part, &ioapic);
    REQUIRE(bus_res.has_value());
    auto qbus = std::move(*bus_res);

    auto adb1_res = qiv::devices::QivAdbBridge::create(qbus, {.port = 0});
    REQUIRE(adb1_res.has_value());
    auto adb1 = std::move(*adb1_res);
    const uint16_t reused_port = adb1->bound_port();
    REQUIRE(reused_port != 0u);
    auto* ctrl = reinterpret_cast<QivAdbControlPage*>(adb1->aux_host_ptr());
    adb1->start();

    // Connect a live client and leave it connected while QivAdbBridge shuts down (active server close).
    SOCKET live_client = connect_loopback(reused_port);
    REQUIRE(live_client != INVALID_SOCKET);
    for (int i = 0; i < 200 && std::atomic_ref<uint32_t>(ctrl->host_connected).load() != 1u; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    REQUIRE(std::atomic_ref<uint32_t>(ctrl->host_connected).load() == 1u);

    // Exchange a valid ADB header so TCP connection is fully established, then tear down bridge 1
    // while live_client is open and let live_client complete the FIN handshake (entering TIME_WAIT).
    const std::vector<uint8_t> cnxn_banner = {'h', 'o', 's', 't', ':', ':'};
    const QivAdbMessageHeader cnxn_hdr = make_adb_hdr(
        QIV_ADB_CMD_CNXN, QIV_ADB_PROTOCOL_VERSION, QIV_ADB_MAX_PAYLOAD, cnxn_banner);
    REQUIRE(send_all(live_client, &cnxn_hdr, sizeof(cnxn_hdr)));
    REQUIRE(send_all(live_client, cnxn_banner.data(), cnxn_banner.size()));
    // Wait until QivAdbBridge has drained all bytes from the TCP recv buffer so closesocket()
    // performs a graceful FIN (not unread-data RST), matching an idle adb.exe connection.
    auto rx_ring = qiv::abi::SpscRingView::attach(
        adb1->ring_host_ptr() + QIV_ADB_RX_RING_OFFSET,
        sizeof(QivRingHeader) + QIV_ADB_RING_CAPACITY);
    REQUIRE(rx_ring.has_value());
    const size_t expected_rx = sizeof(cnxn_hdr) + cnxn_banner.size();
    for (int i = 0; i < 200 && rx_ring->readable_bytes() < expected_rx; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    REQUIRE(rx_ring->readable_bytes() == expected_rx);

    // Spawn a child process with bInheritHandles=TRUE while QivAdbBridge is open
    // (matches adb.exe fork-server or host child helpers launched while VM is running).
    // If listen_sock_ or client is inheritable, the child pins the port and rebind fails with WSAEADDRINUSE (10048).
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION child_pi{};
    std::wstring child_cmd = L"cmd.exe /c ping -n 10 127.0.0.1 >nul";
    std::vector<wchar_t> cmd_buf(child_cmd.begin(), child_cmd.end());
    cmd_buf.push_back(L'\0');
    REQUIRE(CreateProcessW(nullptr, cmd_buf.data(), nullptr, nullptr, TRUE,
                           CREATE_NO_WINDOW, nullptr, nullptr, &si, &child_pi) != 0);
    struct ChildGuard {
        PROCESS_INFORMATION pi{};
        ~ChildGuard() {
            if (pi.hProcess != nullptr) {
                TerminateProcess(pi.hProcess, 0);
                (void)WaitForSingleObject(pi.hProcess, 2000);
                CloseHandle(pi.hProcess);
            }
            if (pi.hThread != nullptr) {
                CloseHandle(pi.hThread);
            }
        }
    } child_guard{child_pi};

    adb1->stop();
    adb1.reset();
    qbus = qiv::vmm::QivBus{};

    // Child is STILL alive: live_client must STILL receive EOF immediately (not held open by child),
    // and rebinding reused_port immediately must NOT hit WSAEADDRINUSE (10048).
    DWORD short_tv = 500;
    setsockopt(live_client, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&short_tv), sizeof(short_tv));
    char eof_ch = 0;
    REQUIRE(recv(live_client, &eof_ch, 1, 0) == 0);
    closesocket(live_client);
    live_client = INVALID_SOCKET;

    // Immediately rebind the exact same port on a fresh partition/QivBus (must NOT hit TIME_WAIT / WSAEADDRINUSE).
    auto part2_res = qiv::vmm::WhpxPartition::create({.vcpu_count = 1});
    REQUIRE(part2_res.has_value());
    auto part2 = std::move(*part2_res);
    auto bus2_res = qiv::vmm::QivBus::create(part2, &ioapic);
    REQUIRE(bus2_res.has_value());
    auto qbus2 = std::move(*bus2_res);
    auto adb2_res = qiv::devices::QivAdbBridge::create(qbus2, {.port = reused_port});
    INFO("adb2_error=" << (adb2_res.has_value() ? std::string{} : adb2_res.error()));
    REQUIRE(adb2_res.has_value());
    REQUIRE((*adb2_res)->bound_port() == reused_port);
    (*adb2_res)->stop();
}

TEST_CASE("QivAdbBridge closes TCP session cleanly when guest adbd restarts (adb root)", "[devices][adb][root][hw]") {
    WSADATA wsa_guard{};
    REQUIRE(WSAStartup(MAKEWORD(2, 2), &wsa_guard) == 0);
    struct WsaCleanup { ~WsaCleanup() { WSACleanup(); } } wsa_cleanup;

    auto part_res = qiv::vmm::WhpxPartition::create({.vcpu_count = 1});
    REQUIRE(part_res.has_value());
    auto part = std::move(*part_res);
    qiv::vmm::VirtualIoApic ioapic([](uint32_t, uint32_t, bool, bool) {});
    auto bus_res = qiv::vmm::QivBus::create(part, &ioapic);
    REQUIRE(bus_res.has_value());
    auto qbus = std::move(*bus_res);

    auto adb_res = qiv::devices::QivAdbBridge::create(qbus, {.port = 0u});
    REQUIRE(adb_res.has_value());
    auto adb = std::move(*adb_res);
    adb->start();

    const size_t ring_bytes = sizeof(QivRingHeader) + QIV_ADB_RING_CAPACITY;
    auto tx_ring = qiv::abi::SpscRingView::attach(adb->ring_host_ptr() + QIV_ADB_TX_RING_OFFSET, ring_bytes);
    auto rx_ring = qiv::abi::SpscRingView::attach(adb->ring_host_ptr() + QIV_ADB_RX_RING_OFFSET, ring_bytes);
    REQUIRE(tx_ring.has_value());
    REQUIRE(rx_ring.has_value());
    auto* ctrl = reinterpret_cast<QivAdbControlPage*>(adb->aux_host_ptr());

    std::atomic_ref<uint32_t>(ctrl->guest_ready).store(1u, std::memory_order_release);

    SOCKET client = connect_loopback(adb->bound_port());
    REQUIRE(client != INVALID_SOCKET);
    struct SockGuard {
        SOCKET s = INVALID_SOCKET;
        ~SockGuard() {
            if (s != INVALID_SOCKET) { closesocket(s); }
        }
    } sg{client};

    for (int i = 0; i < 200 && std::atomic_ref<uint32_t>(ctrl->host_connected).load() == 0u; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    REQUIRE(std::atomic_ref<uint32_t>(ctrl->host_connected).load() == 1u);
    const uint32_t sess1 = std::atomic_ref<uint32_t>(ctrl->host_session_id).load();

    // Authenticate session via guest CNXN before opening root: service (S4.5 / #20).
    {
        const std::vector<uint8_t> cnxn_banner = {'d', 'e', 'v', 'i', 'c', 'e', ':', ':'};
        const QivAdbMessageHeader guest_cnxn = make_adb_hdr(
            QIV_ADB_CMD_CNXN, QIV_ADB_PROTOCOL_VERSION, QIV_ADB_MAX_PAYLOAD, cnxn_banner);
        bool wake_cnxn = false;
        REQUIRE(tx_ring->push(std::as_bytes(std::span(&guest_cnxn, 1)), wake_cnxn));
        REQUIRE(tx_ring->push(std::as_bytes(std::span(cnxn_banner)), wake_cnxn));
        SetEvent(adb->doorbell_event());

        QivAdbMessageHeader rx_cnxn{};
        std::vector<uint8_t> rx_banner(cnxn_banner.size());
        REQUIRE(recv_all(client, &rx_cnxn, sizeof(rx_cnxn)));
        REQUIRE(recv_all(client, rx_banner.data(), rx_banner.size()));
        REQUIRE(rx_cnxn.command == QIV_ADB_CMD_CNXN);
    }

    // Send OPEN("root:\0") over TCP -> host forwards to rx_ring and arms guest-restart watch.
    const std::vector<uint8_t> open_root = {'r', 'o', 'o', 't', ':', '\0'};
    const QivAdbMessageHeader open_hdr = make_adb_hdr(QIV_ADB_CMD_OPEN, 1u, 0u, open_root);
    REQUIRE(send_all(client, &open_hdr, sizeof(open_hdr)));
    REQUIRE(send_all(client, open_root.data(), open_root.size()));
    for (int i = 0; i < 200 && rx_ring->readable_bytes() < sizeof(open_hdr) + open_root.size(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    REQUIRE(rx_ring->readable_bytes() == sizeof(open_hdr) + open_root.size());

    // Guest replies WRTE("restarting adbd as root\n") + CLSE, then closes /dev/qiv_adb (guest_ready -> 0 -> 1).
    const std::string reply_str = "restarting adbd as root\n";
    const std::vector<uint8_t> reply_vec(reply_str.begin(), reply_str.end());
    const QivAdbMessageHeader wrte_hdr = make_adb_hdr(QIV_ADB_CMD_WRTE, 2u, 1u, reply_vec);
    const QivAdbMessageHeader clse_hdr = make_adb_hdr(QIV_ADB_CMD_CLSE, 2u, 1u, {});
    bool wake = false;
    REQUIRE(tx_ring->push(std::as_bytes(std::span(&wrte_hdr, 1)), wake));
    REQUIRE(tx_ring->push(std::as_bytes(std::span(reply_vec)), wake));
    REQUIRE(tx_ring->push(std::as_bytes(std::span(&clse_hdr, 1)), wake));
    SetEvent(adb->doorbell_event());

    // Client receives WRTE + CLSE cleanly.
    DWORD tv = 1000;
    setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
    std::vector<uint8_t> rx_buf(sizeof(wrte_hdr) + reply_vec.size() + sizeof(clse_hdr));
    REQUIRE(recv_all(client, rx_buf.data(), rx_buf.size()));

    // Simulate adbd exiting (guest_ready=0) and restarting 20 ms later (guest_ready=1) WITHOUT ringing doorbell.
    std::atomic_ref<uint32_t>(ctrl->guest_ready).store(0u, std::memory_order_release);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    std::atomic_ref<uint32_t>(ctrl->guest_ready).store(1u, std::memory_order_release);

    // Client MUST observe TCP EOF cleanly so host `adb root` exits and reconnects to root adbd!
    char eof_ch = 0;
    REQUIRE(recv(client, &eof_ch, 1, 0) == 0);
    for (int i = 0; i < 200 && std::atomic_ref<uint32_t>(ctrl->host_connected).load() != 0u; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    REQUIRE(std::atomic_ref<uint32_t>(ctrl->host_connected).load() == 0u);

    // Subsequent reconnect increments host_session_id cleanly.
    SOCKET client2 = connect_loopback(adb->bound_port());
    REQUIRE(client2 != INVALID_SOCKET);
    for (int i = 0; i < 200 && std::atomic_ref<uint32_t>(ctrl->host_session_id).load() == sess1; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    REQUIRE(std::atomic_ref<uint32_t>(ctrl->host_session_id).load() == sess1 + 1u);
    closesocket(client2);
    adb->stop();
}

TEST_CASE("Unauthenticated ADB client sending OPEN cannot lock out a real client", "[devices][adb][f14]") {
    WSADATA wsa_guard{};
    REQUIRE(WSAStartup(MAKEWORD(2, 2), &wsa_guard) == 0);
    struct WsaCleanup { ~WsaCleanup() { WSACleanup(); } } wsa_cleanup;

    struct alignas(64) Aligned64 {
        uint8_t b[64];
    };
    std::vector<Aligned64> ring_blocks((QIV_ADB_RING_SHMEM_SIZE + 63u) / 64u);
    std::vector<Aligned64> aux_blocks((4096u + 63u) / 64u);
    std::span<uint8_t> ring_mem(reinterpret_cast<uint8_t*>(ring_blocks.data()), QIV_ADB_RING_SHMEM_SIZE);
    std::span<uint8_t> aux_mem(reinterpret_cast<uint8_t*>(aux_blocks.data()), 4096u);

    std::atomic<int64_t> offset_ms{0};
    const auto t0 = std::chrono::steady_clock::now();
    auto adb_res = qiv::devices::QivAdbBridge::create_for_test(
        ring_mem,
        aux_mem,
        {.port = 0u},
        [&]() { return t0 + std::chrono::milliseconds(offset_ms.load(std::memory_order_acquire)); });
    REQUIRE(adb_res.has_value());
    auto adb = std::move(*adb_res);
    auto* ctrl = reinterpret_cast<QivAdbControlPage*>(adb->aux_host_ptr());
    adb->start();

    // Attacker connects and sends OPEN before guest ever sent CNXN.
    SOCKET attacker = connect_loopback(adb->bound_port());
    REQUIRE(attacker != INVALID_SOCKET);
    DWORD short_tv = 500;
    setsockopt(attacker, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&short_tv), sizeof(short_tv));
    for (int i = 0; i < 200 && std::atomic_ref<uint32_t>(ctrl->host_connected).load() == 0u; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    REQUIRE(std::atomic_ref<uint32_t>(ctrl->host_connected).load() == 1u);
    const uint32_t atk_sess = std::atomic_ref<uint32_t>(ctrl->host_session_id).load();

    const std::vector<uint8_t> svc = {'s', 'h', 'e', 'l', 'l', ':', '\0'};
    const QivAdbMessageHeader open_hdr = make_adb_hdr(QIV_ADB_CMD_OPEN, 1u, 0u, svc);
    REQUIRE(send_all(attacker, &open_hdr, sizeof(open_hdr)));
    REQUIRE(send_all(attacker, svc.data(), svc.size()));

    // Host MUST drop the unauthenticated attacker immediately (FIN, RST, or ABORT — never timeout).
    char eof_ch = 0;
    const int atk_rc = recv(attacker, &eof_ch, 1, 0);
    const int atk_err = (atk_rc == SOCKET_ERROR) ? WSAGetLastError() : 0;
    closesocket(attacker);
    CAPTURE(atk_rc, atk_err);
    REQUIRE((atk_rc == 0 || atk_err == WSAECONNRESET || atk_err == WSAECONNABORTED));
    for (int i = 0; i < 200 && std::atomic_ref<uint32_t>(ctrl->host_connected).load() != 0u; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    REQUIRE(std::atomic_ref<uint32_t>(ctrl->host_connected).load() == 0u);

    // Second legitimate client MUST now be accepted cleanly.
    SOCKET legit = connect_loopback(adb->bound_port());
    REQUIRE(legit != INVALID_SOCKET);
    for (int i = 0; i < 200 && std::atomic_ref<uint32_t>(ctrl->host_session_id).load() <= atk_sess; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    const uint32_t legit_sess = std::atomic_ref<uint32_t>(ctrl->host_session_id).load();
    REQUIRE(legit_sess > atk_sess);

    // 2. Unauthenticated client sending CNXN is protected during < 5 s grace, and replaced at >= 5 s.
    const std::vector<uint8_t> host_banner = {'h', 'o', 's', 't', ':', ':'};
    const QivAdbMessageHeader host_cnxn = make_adb_hdr(
        QIV_ADB_CMD_CNXN, QIV_ADB_PROTOCOL_VERSION, QIV_ADB_MAX_PAYLOAD, host_banner);
    REQUIRE(send_all(legit, &host_cnxn, sizeof(host_cnxn)));
    REQUIRE(send_all(legit, host_banner.data(), host_banner.size()));
    setsockopt(legit, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&short_tv), sizeof(short_tv));

    offset_ms.store(4000, std::memory_order_release); // 4 s < 5 s grace
    {
        SOCKET early_newcomer = connect_loopback(adb->bound_port());
        REQUIRE(early_newcomer != INVALID_SOCKET);
        setsockopt(early_newcomer, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&short_tv), sizeof(short_tv));
        char ch = 0;
        REQUIRE(recv(early_newcomer, &ch, 1, 0) <= 0); // Rejected while legit is inside 5 s grace
        closesocket(early_newcomer);
        REQUIRE(std::atomic_ref<uint32_t>(ctrl->host_session_id).load() == legit_sess);
    }

    // Guest sends AUTH containing a fake CNXN header inside its payload: must NOT authenticate legit!
    auto tx_ring = qiv::abi::SpscRingView::attach(
        adb->ring_host_ptr() + QIV_ADB_TX_RING_OFFSET,
        sizeof(QivRingHeader) + QIV_ADB_RING_CAPACITY);
    auto rx_ring = qiv::abi::SpscRingView::attach(
        adb->ring_host_ptr() + QIV_ADB_RX_RING_OFFSET,
        sizeof(QivRingHeader) + QIV_ADB_RING_CAPACITY);
    REQUIRE(tx_ring.has_value());
    REQUIRE(rx_ring.has_value());
    {
        const QivAdbMessageHeader fake_cnxn = make_adb_hdr(QIV_ADB_CMD_CNXN, 0u, 0u, {});
        std::vector<uint8_t> auth_payload(sizeof(fake_cnxn));
        std::memcpy(auth_payload.data(), &fake_cnxn, sizeof(fake_cnxn));
        const QivAdbMessageHeader auth_hdr = make_adb_hdr(QIV_ADB_CMD_AUTH, 1u, 0u, auth_payload);
        bool wake = false;
        REQUIRE(tx_ring->push(std::as_bytes(std::span(&auth_hdr, 1)), wake));
        REQUIRE(tx_ring->push(std::as_bytes(std::span(auth_payload)), wake));
        SetEvent(adb->doorbell_event());

        QivAdbMessageHeader got_auth{};
        std::vector<uint8_t> got_payload(auth_payload.size());
        REQUIRE(recv_all(legit, &got_auth, sizeof(got_auth)));
        REQUIRE(recv_all(legit, got_payload.data(), got_payload.size()));
        REQUIRE(got_auth.command == QIV_ADB_CMD_AUTH);
    }

    // Advance injected clock to 5 s: unauthenticated legit IS now replaced by newcomer!
    offset_ms.store(5000, std::memory_order_release);
    SOCKET authed = connect_loopback(adb->bound_port());
    REQUIRE(authed != INVALID_SOCKET);
    setsockopt(authed, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&short_tv), sizeof(short_tv));
    REQUIRE(recv(legit, &eof_ch, 1, 0) == 0);
    closesocket(legit);
    for (int i = 0; i < 200 && std::atomic_ref<uint32_t>(ctrl->host_session_id).load() <= legit_sess; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    const uint32_t authed_sess = std::atomic_ref<uint32_t>(ctrl->host_session_id).load();
    REQUIRE(authed_sess > legit_sess);

    // 3. Guest sends real CNXN (split across two pushes to verify fragmented header parsing):
    //    authed is now authenticated, allowed to send OPEN, and protected even after 1 hour.
    {
        const std::vector<uint8_t> dev_banner = {'d', 'e', 'v', 'i', 'c', 'e', ':', ':'};
        const QivAdbMessageHeader guest_cnxn = make_adb_hdr(
            QIV_ADB_CMD_CNXN, QIV_ADB_PROTOCOL_VERSION, QIV_ADB_MAX_PAYLOAD, dev_banner);
        const auto* raw = reinterpret_cast<const std::byte*>(&guest_cnxn);
        bool wake = false;
        REQUIRE(tx_ring->push(std::span<const std::byte>(raw, 10u), wake));
        SetEvent(adb->doorbell_event());
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        REQUIRE(tx_ring->push(std::span<const std::byte>(raw + 10u, sizeof(guest_cnxn) - 10u), wake));
        REQUIRE(tx_ring->push(std::as_bytes(std::span(dev_banner)), wake));
        SetEvent(adb->doorbell_event());

        QivAdbMessageHeader got_cnxn{};
        std::vector<uint8_t> got_banner(dev_banner.size());
        REQUIRE(recv_all(authed, &got_cnxn, sizeof(got_cnxn)));
        REQUIRE(recv_all(authed, got_banner.data(), got_banner.size()));
        REQUIRE(got_cnxn.command == QIV_ADB_CMD_CNXN);
    }

    // Authenticated client can send OPEN cleanly.
    const uint32_t rx_before = rx_ring->readable_bytes();
    REQUIRE(send_all(authed, &open_hdr, sizeof(open_hdr)));
    REQUIRE(send_all(authed, svc.data(), svc.size()));
    for (int i = 0; i < 200 && rx_ring->readable_bytes() < rx_before + sizeof(open_hdr) + svc.size(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    REQUIRE(rx_ring->readable_bytes() >= rx_before + sizeof(open_hdr) + svc.size());

    // Even 1 hour later, an authenticated client is NEVER displaced by a newcomer.
    offset_ms.store(3605000, std::memory_order_release);
    {
        SOCKET intruder = connect_loopback(adb->bound_port());
        REQUIRE(intruder != INVALID_SOCKET);
        setsockopt(intruder, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&short_tv), sizeof(short_tv));
        char ch = 0;
        REQUIRE(recv(intruder, &ch, 1, 0) <= 0);
        closesocket(intruder);
        REQUIRE(std::atomic_ref<uint32_t>(ctrl->host_session_id).load() == authed_sess);
    }

    // 4. Disconnect resets auth state: next client starts unauthenticated and is dropped on OPEN.
    closesocket(authed);
    for (int i = 0; i < 200 && std::atomic_ref<uint32_t>(ctrl->host_connected).load() != 0u; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    REQUIRE(std::atomic_ref<uint32_t>(ctrl->host_connected).load() == 0u);

    SOCKET post_reset = connect_loopback(adb->bound_port());
    REQUIRE(post_reset != INVALID_SOCKET);
    setsockopt(post_reset, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&short_tv), sizeof(short_tv));
    for (int i = 0; i < 200 && std::atomic_ref<uint32_t>(ctrl->host_connected).load() == 0u; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    REQUIRE(send_all(post_reset, &open_hdr, sizeof(open_hdr)));
    REQUIRE(send_all(post_reset, svc.data(), svc.size()));
    const int post_rc = recv(post_reset, &eof_ch, 1, 0);
    const int post_err = (post_rc == SOCKET_ERROR) ? WSAGetLastError() : 0;
    CAPTURE(post_rc, post_err);
    REQUIRE((post_rc == 0 || post_err == WSAECONNRESET || post_err == WSAECONNABORTED));
    for (int i = 0; i < 200 && std::atomic_ref<uint32_t>(ctrl->host_connected).load() != 0u; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    REQUIRE(std::atomic_ref<uint32_t>(ctrl->host_connected).load() == 0u);
    closesocket(post_reset);
    adb->stop();
}

TEST_CASE("AdbClientPolicy protects only guest-authenticated clients and enforces 5s grace",
          "[devices][adb][f14]") {
    using qiv::devices::AdbClientPolicy;
    const auto t0 = std::chrono::steady_clock::now();
    AdbClientPolicy p{.authenticated = false, .connected_at = t0};
    REQUIRE(p.client_may_send(QIV_ADB_CMD_CNXN));
    REQUIRE(p.client_may_send(QIV_ADB_CMD_AUTH));
    REQUIRE_FALSE(p.client_may_send(QIV_ADB_CMD_OPEN));
    REQUIRE_FALSE(p.client_may_send(QIV_ADB_CMD_WRTE));
    REQUIRE_FALSE(p.may_be_replaced(t0 + std::chrono::seconds(4)));
    REQUIRE(p.may_be_replaced(t0 + std::chrono::seconds(5)));

    p.guest_sent(QIV_ADB_CMD_AUTH);
    REQUIRE_FALSE(p.authenticated);
    p.guest_sent(QIV_ADB_CMD_CNXN);
    REQUIRE(p.authenticated);
    REQUIRE_FALSE(p.may_be_replaced(t0 + std::chrono::hours(1)));
    REQUIRE(p.client_may_send(QIV_ADB_CMD_OPEN));
    REQUIRE(p.client_may_send(QIV_ADB_CMD_WRTE));
}

#if defined(QIV_ENABLE_TEST_HOOKS)
TEST_CASE("QivAdbBridge worker exception marks device failed without killing VMM or QivNetDevice",
          "[devices][adb][f14]") {
    struct alignas(64) AlignedBlock {
        uint8_t b[64]{};
    };
    std::vector<AlignedBlock> adb_ring_blocks((QIV_ADB_RING_SHMEM_SIZE + 63u) / 64u);
    std::vector<AlignedBlock> adb_aux_blocks((4096u + 63u) / 64u);
    std::vector<AlignedBlock> net_ring_blocks((QIV_NET_RING_TOTAL_SIZE + 63u) / 64u);
    std::vector<AlignedBlock> net_aux_blocks((QIV_NET_AUX_SIZE + 63u) / 64u);

    auto adb_res = qiv::devices::QivAdbBridge::create_for_test(
        std::span<uint8_t>(reinterpret_cast<uint8_t*>(adb_ring_blocks.data()), QIV_ADB_RING_SHMEM_SIZE),
        std::span<uint8_t>(reinterpret_cast<uint8_t*>(adb_aux_blocks.data()), 4096u),
        qiv::devices::QivAdbConfig{.port = 0});
    REQUIRE(adb_res.has_value());
    auto adb = std::move(*adb_res);

    auto net_res = qiv::devices::QivNetDevice::create_for_test(
        std::span<uint8_t>(reinterpret_cast<uint8_t*>(net_ring_blocks.data()), QIV_NET_RING_TOTAL_SIZE),
        std::span<uint8_t>(reinterpret_cast<uint8_t*>(net_aux_blocks.data()), QIV_NET_AUX_SIZE),
        qiv::devices::QivNetConfig{},
        [](std::string&) -> std::optional<std::vector<uint32_t>> {
            return std::vector<uint32_t>{0xCB007107u}; // 203.0.113.7
        });
    REQUIRE(net_res.has_value());
    auto net = std::move(*net_res);

    adb->start();
    net->start();
    REQUIRE_FALSE(adb->is_failed());
    REQUIRE_FALSE(net->is_failed());

    auto* ctrl = reinterpret_cast<QivAdbControlPage*>(adb->aux_host_ptr());
    SOCKET client = connect_loopback(adb->bound_port());
    REQUIRE(client != INVALID_SOCKET);
    const DWORD short_tv = 1000;
    setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&short_tv), sizeof(short_tv));
    for (int i = 0; i < 200 && std::atomic_ref<uint32_t>(ctrl->host_connected).load() == 0u; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    REQUIRE(std::atomic_ref<uint32_t>(ctrl->host_connected).load() == 1u);

    // Inject std::bad_alloc in QivAdbBridge worker: process must stay alive, device must
    // transition to failed, drop the active client, and leave sibling QivNetDevice healthy.
    adb->set_worker_fault_for_test(true);
    for (int i = 0; i < 200 && !adb->is_failed(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    REQUIRE(adb->is_failed());
    REQUIRE(std::atomic_ref<uint32_t>(ctrl->host_connected).load() == 0u);

    char ch = 0;
    const int rc = recv(client, &ch, 1, 0);
    const int err = (rc == SOCKET_ERROR) ? WSAGetLastError() : 0;
    CAPTURE(rc, err);
    REQUIRE((rc == 0 || err == WSAECONNRESET || err == WSAECONNABORTED));
    closesocket(client);

    // Sibling QivNetDevice must still serve ARP on its own live worker thread.
    std::array<uint8_t, 42> arp{};
    std::memset(arp.data() + 0u, 0xFF, 6u);
    arp[6] = 0x52u; arp[7] = 0x54u; arp[8] = 0x00u; arp[9] = 0x12u; arp[10] = 0x34u; arp[11] = 0x15u;
    arp[12] = 0x08u; arp[13] = 0x06u; // ARP
    arp[15] = 1u; arp[16] = 0x08u; arp[18] = 6u; arp[19] = 4u; arp[21] = 1u;
    std::memcpy(arp.data() + 22u, arp.data() + 6u, 6u);
    arp[28] = 10u; arp[29] = 0u; arp[30] = 2u; arp[31] = 15u;
    arp[38] = 10u; arp[39] = 0u; arp[40] = 2u; arp[41] = 2u; // target = gateway 10.0.2.2
    REQUIRE(net->push_tx_frame_for_test(arp));
    std::optional<std::vector<uint8_t>> reply;
    for (int i = 0; i < 200 && !reply.has_value(); ++i) {
        reply = net->pop_rx_frame_for_test();
        if (!reply.has_value()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }
    REQUIRE(reply.has_value());
    REQUIRE(reply->size() == 42u);
    REQUIRE((*reply)[21] == 2u); // ARP reply
    REQUIRE_FALSE(net->is_failed());

    adb->stop();
    net->stop();
}
#endif

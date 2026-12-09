// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "devices/qiv_adb.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace qiv::devices {

namespace {

std::string format_wsa_err(const char* step, int err) {
    char buf[192];
    std::snprintf(buf, sizeof(buf), "%s failed (WSA error %d)", step, err);
    return std::string(buf);
}

bool is_valid_adb_header(const QivAdbMessageHeader& hdr) noexcept {
    if (hdr.magic != (hdr.command ^ 0xFFFFFFFFu)) {
        return false;
    }
    if (hdr.data_length > QIV_ADB_MAX_PAYLOAD) {
        return false;
    }
    switch (hdr.command) {
    case QIV_ADB_CMD_SYNC:
    case QIV_ADB_CMD_CNXN:
    case QIV_ADB_CMD_AUTH:
    case QIV_ADB_CMD_OPEN:
    case QIV_ADB_CMD_OKAY:
    case QIV_ADB_CMD_CLSE:
    case QIV_ADB_CMD_WRTE:
        return true;
    default:
        return false;
    }
}

} // namespace

QivAdbBridge::~QivAdbBridge() {
    stop();
    if (stop_event_ != nullptr) {
        CloseHandle(stop_event_);
        stop_event_ = nullptr;
    }
    if (client_event_ != WSA_INVALID_EVENT) {
        WSACloseEvent(client_event_);
        client_event_ = WSA_INVALID_EVENT;
    }
    if (listen_event_ != WSA_INVALID_EVENT) {
        WSACloseEvent(listen_event_);
        listen_event_ = WSA_INVALID_EVENT;
    }
    if (listen_sock_ != INVALID_SOCKET) {
        closesocket(listen_sock_);
        listen_sock_ = INVALID_SOCKET;
    }
    if (wsa_initialized_) {
        WSACleanup();
        wsa_initialized_ = false;
    }
}

std::expected<std::unique_ptr<QivAdbBridge>, std::string> QivAdbBridge::create(
    qiv::vmm::QivBus& bus,
    const QivAdbConfig& cfg) {
    auto bridge = std::unique_ptr<QivAdbBridge>(new QivAdbBridge());

    WSADATA wsa_data{};
    const int wsa_rc = WSAStartup(MAKEWORD(2, 2), &wsa_data);
    if (wsa_rc != 0) {
        return std::unexpected(format_wsa_err("WSAStartup", wsa_rc));
    }
    bridge->wsa_initialized_ = true;

    // Create non-inheritable socket so child processes (e.g. adb fork-server or --wait-pid
    // restart helpers) can never inherit listen_sock_ and pin the ADB port across VM restarts.
    SOCKET sock = WSASocketW(
        AF_INET, SOCK_STREAM, IPPROTO_TCP, nullptr, 0,
        WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
    if (sock == INVALID_SOCKET) {
        return std::unexpected(format_wsa_err("WSASocketW(AF_INET)", WSAGetLastError()));
    }
    bridge->listen_sock_ = sock;

    // Enforce exclusive loopback ownership; never allow wildcard/hijack bindings.
    const BOOL exclusive = TRUE;
    setsockopt(sock, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
               reinterpret_cast<const char*>(&exclusive), sizeof(exclusive));

    // Architectural Pitfall #8: hard-coded strictly to 127.0.0.1 (INADDR_LOOPBACK).
    sockaddr_in bind_addr{};
    bind_addr.sin_family = AF_INET;
    bind_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bind_addr.sin_port = htons(cfg.port);

    if (bind(sock, reinterpret_cast<const sockaddr*>(&bind_addr), sizeof(bind_addr)) == SOCKET_ERROR) {
        return std::unexpected(format_wsa_err("bind(127.0.0.1)", WSAGetLastError()));
    }

    sockaddr_in actual_addr{};
    int actual_len = sizeof(actual_addr);
    if (getsockname(sock, reinterpret_cast<sockaddr*>(&actual_addr), &actual_len) == SOCKET_ERROR) {
        return std::unexpected(format_wsa_err("getsockname", WSAGetLastError()));
    }
    bridge->bound_ipv4_host_order_ = ntohl(actual_addr.sin_addr.s_addr);
    bridge->bound_port_ = ntohs(actual_addr.sin_port);
    if (bridge->bound_ipv4_host_order_ != INADDR_LOOPBACK) {
        return std::unexpected("QivAdbBridge::create: bound address is not 127.0.0.1");
    }

    if (listen(sock, 4) == SOCKET_ERROR) {
        return std::unexpected(format_wsa_err("listen", WSAGetLastError()));
    }

    bridge->listen_event_ = WSACreateEvent();
    bridge->client_event_ = WSACreateEvent();
    bridge->stop_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (bridge->listen_event_ == WSA_INVALID_EVENT ||
        bridge->client_event_ == WSA_INVALID_EVENT ||
        bridge->stop_event_ == nullptr) {
        return std::unexpected("QivAdbBridge::create: failed creating WSA/Win32 wait events");
    }

    if (WSAEventSelect(sock, bridge->listen_event_, FD_ACCEPT) == SOCKET_ERROR) {
        return std::unexpected(format_wsa_err("WSAEventSelect(listen)", WSAGetLastError()));
    }

    auto alloc_res = bus.register_device(QIV_DEV_ADB, QIV_ADB_RING_SHMEM_SIZE, 4096ULL, 0ULL);
    if (!alloc_res.has_value()) {
        return std::unexpected(alloc_res.error());
    }
    bridge->bus_ = &bus;
    bridge->alloc_ = *alloc_res;

    const size_t ring_bytes = sizeof(QivRingHeader) + QIV_ADB_RING_CAPACITY;
    if (!qiv::abi::SpscRingView::init(bridge->alloc_.ring_host_ptr + QIV_ADB_TX_RING_OFFSET, ring_bytes) ||
        !qiv::abi::SpscRingView::init(bridge->alloc_.ring_host_ptr + QIV_ADB_RX_RING_OFFSET, ring_bytes)) {
        return std::unexpected("QivAdbBridge::create: failed initializing 2 MiB bidirectional SPSC rings");
    }

    QivAdbControlPage ctrl{};
    ctrl.magic = QIV_ADB_MAGIC;
    ctrl.version = QIV_ADB_VERSION;
    ctrl.host_connected = 0;
    ctrl.host_session_id = 0;
    ctrl.guest_ready = 0;
    ctrl.guest_session_ack = 0;
    ctrl.tx_ring_offset = QIV_ADB_TX_RING_OFFSET;
    ctrl.tx_ring_size = static_cast<uint32_t>(ring_bytes);
    ctrl.rx_ring_offset = QIV_ADB_RX_RING_OFFSET;
    ctrl.rx_ring_size = static_cast<uint32_t>(ring_bytes);
    std::memcpy(bridge->alloc_.aux_host_ptr, &ctrl, sizeof(ctrl));

    return bridge;
}

void QivAdbBridge::start() {
    if (started_) {
        return;
    }
    started_ = true;
    stop_flag_.store(false, std::memory_order_release);
    ResetEvent(stop_event_);
    worker_thread_ = std::thread([this]() { worker_loop(); });
}

void QivAdbBridge::stop() {
    if (!started_) {
        return;
    }
    stop_flag_.store(true, std::memory_order_release);
    SetEvent(stop_event_);
    if (worker_thread_.joinable()) {
        worker_thread_.join();
    }
    started_ = false;
}

void QivAdbBridge::worker_loop() noexcept {
    const size_t ring_bytes = sizeof(QivRingHeader) + QIV_ADB_RING_CAPACITY;
    auto tx_res = qiv::abi::SpscRingView::attach(
        alloc_.ring_host_ptr + QIV_ADB_TX_RING_OFFSET, ring_bytes);
    auto rx_res = qiv::abi::SpscRingView::attach(
        alloc_.ring_host_ptr + QIV_ADB_RX_RING_OFFSET, ring_bytes);
    if (!tx_res.has_value() || !rx_res.has_value()) {
        return;
    }
    auto& tx_ring = *tx_res; // guest -> host
    auto& rx_ring = *rx_res; // host -> guest
    auto* ctrl = reinterpret_cast<QivAdbControlPage*>(alloc_.aux_host_ptr);

    SOCKET client = INVALID_SOCKET;
    enum class InState { ReadHeader, PushHeader, StreamPayload };
    InState in_state = InState::ReadHeader;
    std::array<uint8_t, QIV_ADB_HEADER_BYTES> hdr_buf{};
    size_t hdr_filled = 0;
    size_t hdr_pushed = 0;
    uint32_t payload_remaining = 0;

    std::vector<uint8_t> scratch_in(65536);
    std::vector<uint8_t> out_buf(65536);
    size_t out_offset = 0;
    size_t out_len = 0;
    bool tcp_send_blocked = false;
    bool tcp_recv_backpressured = false;
    bool tcp_peer_closed = false;
    bool client_has_used_streams = false;
    bool saw_guest_ready = false;
    bool open_capture_active = false;
    std::string open_service_prefix;
    std::chrono::steady_clock::time_point guest_restart_watch_until{};
    std::chrono::steady_clock::time_point guest_restart_force_drop_at{};

    auto drain_tx_ring_discard = [&]() {
        std::array<std::byte, 4096> junk{};
        while (tx_ring.pop(junk) > 0) {
        }
    };

    auto drop_client = [&]() {
        if (client != INVALID_SOCKET) {
            WSAEventSelect(client, nullptr, 0);
            closesocket(client);
            client = INVALID_SOCKET;
        }
        WSAResetEvent(client_event_);
        in_state = InState::ReadHeader;
        hdr_filled = 0;
        hdr_pushed = 0;
        payload_remaining = 0;
        out_offset = 0;
        out_len = 0;
        tcp_send_blocked = false;
        tcp_recv_backpressured = false;
        tcp_peer_closed = false;
        client_has_used_streams = false;
        saw_guest_ready = false;
        open_capture_active = false;
        open_service_prefix.clear();
        guest_restart_watch_until = {};
        guest_restart_force_drop_at = {};
        rx_ring.set_host_sleeping(false);

        std::atomic_ref<uint32_t>(ctrl->host_connected).store(0u, std::memory_order_release);
        drain_tx_ring_discard();
        bus_->raise_device_irq(alloc_.slot);
    };

    auto accept_pending_client = [&]() {
        while (true) {
            sockaddr_in peer{};
            int peer_len = sizeof(peer);
            SOCKET accepted = accept(listen_sock_, reinterpret_cast<sockaddr*>(&peer), &peer_len);
            if (accepted == INVALID_SOCKET) {
                break;
            }
            (void)SetHandleInformation(reinterpret_cast<HANDLE>(accepted), HANDLE_FLAG_INHERIT, 0);
            if (client != INVALID_SOCKET) {
                // Protect active streaming sessions (shell/sync/logcat) from stray probes
                // such as adb server's background emulator-5554 scanner, while still allowing
                // an explicit `adb connect` to take over from an idle CNXN-only boot probe.
                char peek = 0;
                const int prc = recv(client, &peek, 1, MSG_PEEK);
                const bool client_dead =
                    (prc == 0) || (prc == SOCKET_ERROR && WSAGetLastError() != WSAEWOULDBLOCK);
                if (!client_dead && client_has_used_streams) {
                    closesocket(accepted);
                    continue;
                }
                drop_client();
            }
            const BOOL nodelay = TRUE;
            setsockopt(accepted, IPPROTO_TCP, TCP_NODELAY,
                       reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));
            const int sock_buf = 1024 * 1024;
            setsockopt(accepted, SOL_SOCKET, SO_RCVBUF,
                       reinterpret_cast<const char*>(&sock_buf), sizeof(sock_buf));
            setsockopt(accepted, SOL_SOCKET, SO_SNDBUF,
                       reinterpret_cast<const char*>(&sock_buf), sizeof(sock_buf));

            WSAResetEvent(client_event_);
            if (WSAEventSelect(accepted, client_event_, FD_READ | FD_WRITE | FD_CLOSE) == SOCKET_ERROR) {
                closesocket(accepted);
                continue;
            }

            client = accepted;
            drain_tx_ring_discard();
            const uint32_t rx_start =
                std::atomic_ref<uint32_t>(rx_ring.header()->write_idx).load(std::memory_order_relaxed);
            std::atomic_ref<uint32_t>(ctrl->session_rx_start).store(rx_start, std::memory_order_release);
            std::atomic_ref<uint32_t>(ctrl->host_session_id).fetch_add(1u, std::memory_order_acq_rel);
            std::atomic_ref<uint32_t>(ctrl->host_connected).store(1u, std::memory_order_release);
            bus_->raise_device_irq(alloc_.slot);
        }
    };

    auto pump_tcp_to_guest = [&]() {
        if (client == INVALID_SOCKET) {
            return;
        }
        bool pushed_any = false;
        tcp_recv_backpressured = false;

        while (client != INVALID_SOCKET) {
            if (in_state == InState::ReadHeader) {
                const int need = static_cast<int>(QIV_ADB_HEADER_BYTES - hdr_filled);
                const int n = recv(client, reinterpret_cast<char*>(hdr_buf.data() + hdr_filled), need, 0);
                if (n > 0) {
                    hdr_filled += static_cast<size_t>(n);
                    if (hdr_filled == QIV_ADB_HEADER_BYTES) {
                        QivAdbMessageHeader hdr{};
                        std::memcpy(&hdr, hdr_buf.data(), sizeof(hdr));
                        if (!is_valid_adb_header(hdr)) {
                            drop_client();
                            break;
                        }
                        if (hdr.command != QIV_ADB_CMD_CNXN && hdr.command != QIV_ADB_CMD_AUTH) {
                            client_has_used_streams = true;
                        }
                        open_capture_active =
                            (hdr.command == QIV_ADB_CMD_OPEN && hdr.data_length > 0u && hdr.data_length <= 64u);
                        open_service_prefix.clear();
                        payload_remaining = hdr.data_length;
                        hdr_pushed = 0;
                        in_state = InState::PushHeader;
                    }
                    continue;
                }
                if (n == 0) {
                    drop_client();
                    break;
                }
                const int err = WSAGetLastError();
                if (err != WSAEWOULDBLOCK) {
                    drop_client();
                }
                break;
            }

            if (in_state == InState::PushHeader) {
                const uint32_t space = rx_ring.writable_bytes();
                if (space == 0) {
                    tcp_recv_backpressured = true;
                    break;
                }
                const size_t chunk = std::min<size_t>(QIV_ADB_HEADER_BYTES - hdr_pushed, space);
                bool unused_db = false;
                if (rx_ring.push(
                        std::span<const std::byte>(
                            reinterpret_cast<const std::byte*>(hdr_buf.data() + hdr_pushed), chunk),
                        unused_db)) {
                    hdr_pushed += chunk;
                    pushed_any = true;
                    if (hdr_pushed == QIV_ADB_HEADER_BYTES) {
                        hdr_filled = 0;
                        hdr_pushed = 0;
                        in_state = (payload_remaining > 0) ? InState::StreamPayload : InState::ReadHeader;
                    }
                    continue;
                }
                tcp_recv_backpressured = true;
                break;
            }

            // InState::StreamPayload
            const uint32_t space = rx_ring.writable_bytes();
            if (space == 0) {
                tcp_recv_backpressured = true;
                break;
            }
            const size_t to_recv = std::min<size_t>({
                static_cast<size_t>(payload_remaining),
                static_cast<size_t>(space),
                scratch_in.size()});
            const int n = recv(client, reinterpret_cast<char*>(scratch_in.data()),
                               static_cast<int>(to_recv), 0);
            if (n > 0) {
                bool unused_db = false;
                const bool ok = rx_ring.push(
                    std::span<const std::byte>(
                        reinterpret_cast<const std::byte*>(scratch_in.data()),
                        static_cast<size_t>(n)),
                    unused_db);
                if (!ok) {
                    drop_client();
                    break;
                }
                pushed_any = true;
                if (open_capture_active && open_service_prefix.size() < 16u) {
                    const size_t take = std::min<size_t>(
                        16u - open_service_prefix.size(), static_cast<size_t>(n));
                    open_service_prefix.append(reinterpret_cast<const char*>(scratch_in.data()), take);
                }
                payload_remaining -= static_cast<uint32_t>(n);
                if (payload_remaining == 0) {
                    if (open_capture_active) {
                        const std::string_view svc(open_service_prefix);
                        if (svc.starts_with("root:") || svc.starts_with("unroot:") ||
                            svc.starts_with("tcpip:") || svc.starts_with("usb:")) {
                            guest_restart_watch_until =
                                std::chrono::steady_clock::now() + std::chrono::seconds(3);
                        }
                        open_capture_active = false;
                        open_service_prefix.clear();
                    }
                    in_state = InState::ReadHeader;
                }
                continue;
            }
            if (n == 0) {
                drop_client();
                break;
            }
            const int err = WSAGetLastError();
            if (err != WSAEWOULDBLOCK) {
                drop_client();
            }
            break;
        }

        if (pushed_any) {
            bus_->raise_device_irq(alloc_.slot);
        }
        if (tcp_peer_closed && !tcp_recv_backpressured && client != INVALID_SOCKET) {
            drop_client();
        }
    };

    auto pump_guest_to_tcp = [&]() {
        if (client == INVALID_SOCKET) {
            drain_tx_ring_discard();
            return;
        }
        while (client != INVALID_SOCKET && !tcp_send_blocked) {
            if (out_offset == out_len) {
                out_offset = 0;
                out_len = tx_ring.pop(std::span<std::byte>(
                    reinterpret_cast<std::byte*>(out_buf.data()), out_buf.size()));
                if (out_len == 0) {
                    break;
                }
                if (guest_restart_watch_until != std::chrono::steady_clock::time_point{} &&
                    guest_restart_force_drop_at == std::chrono::steady_clock::time_point{}) {
                    const std::string_view chunk_sv(
                        reinterpret_cast<const char*>(out_buf.data()), out_len);
                    if (chunk_sv.find("restarting adbd as ") != std::string_view::npos ||
                        chunk_sv.find("restarting in ") != std::string_view::npos) {
                        guest_restart_force_drop_at =
                            std::chrono::steady_clock::now() + std::chrono::milliseconds(80);
                    }
                }
            }

            const int sent = send(
                client,
                reinterpret_cast<const char*>(out_buf.data() + out_offset),
                static_cast<int>(out_len - out_offset),
                0);
            if (sent > 0) {
                out_offset += static_cast<size_t>(sent);
                continue;
            }
            const int err = WSAGetLastError();
            if (err == WSAEWOULDBLOCK) {
                tcp_send_blocked = true;
                break;
            }
            drop_client();
            break;
        }
    };

    while (!stop_flag_.load(std::memory_order_acquire)) {
        tx_ring.set_host_sleeping(false);
        rx_ring.set_host_sleeping(false);

        pump_tcp_to_guest();
        pump_guest_to_tcp();

        // Detect guest adbd exit/restart (e.g. `adb root` / `adb unroot`) and close the host TCP
        // transport cleanly with FIN once buffered response bytes are flushed, matching USB/TCP adbd.
        if (client != INVALID_SOCKET) {
            const uint32_t gr =
                std::atomic_ref<uint32_t>(ctrl->guest_ready).load(std::memory_order_acquire);
            if (gr != 0u) {
                saw_guest_ready = true;
            } else if (saw_guest_ready && out_offset == out_len && tx_ring.readable_bytes() == 0u) {
                drop_client();
            }
        }
        DWORD wait_timeout_ms = WSA_INFINITE;
        if (client != INVALID_SOCKET &&
            guest_restart_watch_until != std::chrono::steady_clock::time_point{}) {
            const auto now = std::chrono::steady_clock::now();
            if (guest_restart_force_drop_at != std::chrono::steady_clock::time_point{} &&
                now >= guest_restart_force_drop_at &&
                out_offset == out_len && tx_ring.readable_bytes() == 0u) {
                drop_client();
            } else if (now < guest_restart_watch_until) {
                wait_timeout_ms = 2u;
            } else {
                guest_restart_watch_until = {};
                guest_restart_force_drop_at = {};
            }
        }

        // Arm Dekker sleep flags before blocking in WSAWaitForMultipleEvents at 0% idle CPU.
        bool recheck_work = false;
        if (client != INVALID_SOCKET && !tcp_send_blocked) {
            tx_ring.set_host_sleeping(true);
            if (tx_ring.readable_bytes() > 0) {
                recheck_work = true;
            }
        }
        if (client != INVALID_SOCKET && tcp_recv_backpressured) {
            rx_ring.set_host_sleeping(true);
            if (rx_ring.writable_bytes() > 0) {
                recheck_work = true;
            }
        }
        if (recheck_work) {
            continue;
        }

        WSAEVENT events[4] = {
            stop_event_,
            listen_event_,
            alloc_.doorbell_event,
            client_event_,
        };
        const DWORD num_events = (client != INVALID_SOCKET) ? 4u : 3u;
        const DWORD wait_rc = WSAWaitForMultipleEvents(num_events, events, FALSE, wait_timeout_ms, FALSE);
        if (stop_flag_.load(std::memory_order_acquire) || wait_rc == WSA_WAIT_EVENT_0) {
            break;
        }
        if (wait_rc == WSA_WAIT_EVENT_0 + 1) {
            WSANETWORKEVENTS net_ev{};
            WSAEnumNetworkEvents(listen_sock_, listen_event_, &net_ev);
            if ((net_ev.lNetworkEvents & FD_ACCEPT) != 0) {
                accept_pending_client();
            }
        } else if (wait_rc == WSA_WAIT_EVENT_0 + 3 && client != INVALID_SOCKET) {
            WSANETWORKEVENTS net_ev{};
            WSAEnumNetworkEvents(client, client_event_, &net_ev);
            if ((net_ev.lNetworkEvents & FD_WRITE) != 0) {
                tcp_send_blocked = false;
            }
            if ((net_ev.lNetworkEvents & FD_READ) != 0) {
                pump_tcp_to_guest();
            }
            if ((net_ev.lNetworkEvents & FD_CLOSE) != 0 && client != INVALID_SOCKET) {
                // Defer drop_client() if rx_ring is backpressured so buffered TCP tail bytes drain cleanly.
                tcp_peer_closed = true;
                pump_tcp_to_guest();
            }
        }
    }

    if (client != INVALID_SOCKET) {
        drop_client();
    }
    tx_ring.set_host_sleeping(false);
    rx_ring.set_host_sleeping(false);
}

} // namespace qiv::devices

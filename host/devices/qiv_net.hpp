// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <qiv/abi/qiv_net_abi.h>
#include <qiv/abi/qiv_ring.h>
#include "devices/host_address_set.hpp"
#include "devices/qiv_net_tcp.hpp"
#include "vmm/qiv_bus.hpp"

#include <WinSock2.h>
#include <Windows.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace qiv::devices {

struct QivNetConfig {
    bool block_host_loopback = true;
    bool block_private_lan = true;
    uint32_t max_nat_sockets = 512u;
    uint32_t guest_ip = 0x0A00020Fu;   // 10.0.2.15
    uint32_t gateway_ip = 0x0A000202u; // 10.0.2.2
    uint32_t dns_ip = 0x0A000203u;     // 10.0.2.3
    uint32_t upstream_dns = 0x01010101u; // 1.1.1.1 fallback
    // Test-only destination IPv4 alias forwarded to 127.0.0.1 ONLY when block_host_loopback == false.
    uint32_t test_loopback_alias_ip = 0u;
    std::array<uint8_t, 6> guest_mac{0x52u, 0x54u, 0x00u, 0x12u, 0x34u, 0x15u};
};

enum class EthFrameClass : uint8_t {
    Malformed = 0,
    Arp,
    Ipv4Icmp,
    Ipv4Udp,
    Ipv4Tcp,
    BlockedSsrf,
    Unsupported,
};

// Pure SSRF destination check (host-byte-order IPv4).
[[nodiscard]] bool is_blocked_egress_ipv4(
    uint32_t ipv4_host_order,
    bool block_host_loopback = true,
    bool block_private_lan = true) noexcept;
[[nodiscard]] bool is_blocked_egress_ipv4(
    const QivNetConfig& cfg,
    const HostAddressSet& host_addrs,
    uint32_t ipv4_host_order) noexcept;
// Formats a host-byte-order IPv4 strictly from validated numeric octets iff it passes SSRF egress checks.
[[nodiscard]] std::optional<std::string> format_allowed_egress_ipv4(
    uint32_t ipv4_host_order) noexcept;
// Pure frame validator & classifier (tests bounds, EtherType, IPv4 header length, and SSRF policy).
[[nodiscard]] EthFrameClass classify_guest_eth_frame(
    std::span<const uint8_t> eth_frame,
    bool block_host_loopback = true,
    bool block_private_lan = true,
    uint32_t gateway_ip = 0x0A000202u,
    uint32_t dns_ip = 0x0A000203u,
    uint32_t test_loopback_alias_ip = 0u,
    const HostAddressSet* host_addrs = nullptr) noexcept;

// Driverless user-space IPv4 NAT/socket proxy (QIV_DEV_NET, GSI 14, vector 0x46).
// Handles ARP, DHCP (10.0.2.15/24), gateway ICMP echo, DNS forwarding, and non-blocking
// Winsock2 UDP/TCP NAT with strict SSRF host-loopback/link-local blocking and 0% idle CPU.
class QivNetDevice {
public:
    ~QivNetDevice();

    QivNetDevice(const QivNetDevice&) = delete;
    QivNetDevice& operator=(const QivNetDevice&) = delete;
    QivNetDevice(QivNetDevice&&) = delete;
    QivNetDevice& operator=(QivNetDevice&&) = delete;

    [[nodiscard]] static std::expected<std::unique_ptr<QivNetDevice>, std::string> create(
        qiv::vmm::QivBus& bus,
        const QivNetConfig& cfg = {},
        HostAddressSet::EnumeratorFn host_addr_enumerator = {});

    void start();
    void stop();

    [[nodiscard]] bool is_guest_ready() const noexcept;
    [[nodiscard]] uint64_t dropped_ssrf_packets() const noexcept {
        return dropped_ssrf_packets_.load(std::memory_order_acquire);
    }
    [[nodiscard]] uint64_t tx_packets() const noexcept {
        return tx_packets_.load(std::memory_order_acquire);
    }
    [[nodiscard]] uint64_t rx_packets() const noexcept {
        return rx_packets_.load(std::memory_order_acquire);
    }
    [[nodiscard]] size_t active_sockets() const noexcept {
        return active_sockets_.load(std::memory_order_acquire);
    }
    [[nodiscard]] uint64_t tcp_retransmits() const noexcept {
        return tcp_retransmits_.load(std::memory_order_acquire);
    }
    [[nodiscard]] const std::array<uint8_t, 6>& guest_mac() const noexcept {
        return guest_mac_;
    }
    [[nodiscard]] const HostAddressSet& host_addresses() const noexcept {
        return host_addrs_;
    }

private:
    struct NatKey {
        uint8_t proto = 0u;
        uint16_t guest_port = 0u;
        uint32_t dst_ip = 0u;
        uint16_t dst_port = 0u;
        bool operator==(const NatKey&) const noexcept = default;
    };
    struct NatKeyHash {
        size_t operator()(const NatKey& k) const noexcept {
            const uint64_t a = (static_cast<uint64_t>(k.dst_ip) << 16) | k.dst_port;
            const uint64_t b = (static_cast<uint64_t>(k.proto) << 16) | k.guest_port;
            return std::hash<uint64_t>{}(a ^ (b * 0x9E3779B97F4A7C15ULL));
        }
    };
    struct NatFlow {
        static constexpr size_t kMaxTxPendingBytes = 256u * 1024u;
        static constexpr uint8_t kHostWindowScale = 4u;

        SOCKET sock = INVALID_SOCKET;
        uint32_t guest_ip = 0u;
        uint16_t guest_port = 0u;
        uint32_t dst_ip = 0u;
        uint16_t dst_port = 0u;
        uint8_t proto = 0u;
        bool tcp_connected = false;
        bool guest_handshake_acked = false;
        bool guest_fin_received = false;
        bool host_fin_sent = false;
        bool sock_remote_closed = false;
        bool pending_shutdown_send = false;
        bool closing_time_wait = false;
        std::chrono::steady_clock::time_point time_wait_until{};
        uint32_t syn_ack_seq = 0u;
        uint32_t host_seq = 0u;
        uint32_t guest_next_seq = 0u;
        uint16_t peer_mss = 1400u;
        uint8_t peer_wscale = 0u;
        uint8_t host_wscale = 0u;
        bool peer_has_wscale = false;
        uint32_t peer_wnd = 65535u;
        TcpSendWindow send_win{};
        std::vector<uint8_t> tx_pending;
        size_t tx_pending_offset = 0u;
        std::chrono::steady_clock::time_point last_active{};

        [[nodiscard]] size_t tx_pending_remaining() const noexcept {
            return (tx_pending.size() >= tx_pending_offset) ? (tx_pending.size() - tx_pending_offset) : 0u;
        }

        [[nodiscard]] uint16_t host_advertised_window() const noexcept {
            const size_t rem = tx_pending_remaining();
            const size_t avail = (kMaxTxPendingBytes > rem) ? (kMaxTxPendingBytes - rem) : 0u;
            const size_t scaled = avail >> host_wscale;
            return static_cast<uint16_t>(std::min<size_t>(scaled, 65535u));
        }

        void append_tx_pending(std::span<const uint8_t> bytes) {
            if (tx_pending_offset >= tx_pending.size()) {
                tx_pending.clear();
                tx_pending_offset = 0u;
            } else if (tx_pending_offset > 65536u) {
                tx_pending.erase(
                    tx_pending.begin(),
                    tx_pending.begin() + static_cast<std::ptrdiff_t>(tx_pending_offset));
                tx_pending_offset = 0u;
            }
            tx_pending.insert(tx_pending.end(), bytes.begin(), bytes.end());
        }
    };
    struct PollStatus {
        bool more_data = false;
        bool rx_backpressured = false;
        DWORD next_timer_ms = INFINITE;
    };

    QivNetDevice() = default;

    void worker_loop() noexcept;
    void handle_tx_frame(std::span<const uint8_t> frame) noexcept;
    void handle_arp(std::span<const uint8_t> frame) noexcept;
    void handle_icmp(std::span<const uint8_t> frame, uint32_t src_ip, uint32_t dst_ip, size_t ihl) noexcept;
    void handle_udp(std::span<const uint8_t> frame, uint32_t src_ip, uint32_t dst_ip, size_t ihl) noexcept;
    void handle_dhcp(std::span<const uint8_t> payload, uint16_t src_port, uint16_t dst_port) noexcept;
    void handle_tcp(std::span<const uint8_t> frame, uint32_t src_ip, uint32_t dst_ip, size_t ihl) noexcept;
    [[nodiscard]] PollStatus poll_nat_sockets() noexcept;
    void send_syn_ack(const NatFlow& flow) noexcept;
    void send_tcp_packet(
        uint32_t src_ip,
        uint32_t dst_ip,
        uint16_t src_port,
        uint16_t dst_port,
        uint32_t seq,
        uint32_t ack,
        uint8_t flags,
        uint16_t window_field,
        std::span<const uint8_t> options,
        std::span<const uint8_t> payload) noexcept;
    void push_rx_frame(std::span<const uint8_t> eth_frame) noexcept;
    void close_all_flows() noexcept;
    void update_active_socket_count() noexcept;

    qiv::vmm::QivBus* bus_ = nullptr;
    qiv::vmm::QivBusAllocation bus_alloc_{};
    QivNetConfig cfg_{};
    HostAddressSet host_addrs_;
    QivNetControlPage* ctrl_ = nullptr;
    std::optional<qiv::abi::SpscRingView> tx_ring_;
    std::optional<qiv::abi::SpscRingView> rx_ring_;

    std::array<uint8_t, 6> guest_mac_{0x52u, 0x54u, 0x00u, 0x12u, 0x34u, 0x15u};
    std::array<uint8_t, 6> gateway_mac_{0x52u, 0x54u, 0x00u, 0x12u, 0x34u, 0x02u};

    HANDLE stop_event_ = nullptr;
    WSAEVENT net_event_ = WSA_INVALID_EVENT;
    std::atomic<bool> stop_flag_{false};
    std::thread worker_thread_;
    bool wsa_started_ = false;
    uint32_t next_tcp_seq_ = 0x10000001u;
    uint16_t ip_id_ = 1u;

    std::unordered_map<NatKey, NatFlow, NatKeyHash> flows_;
    std::atomic<uint64_t> dropped_ssrf_packets_{0};
    std::atomic<uint64_t> tx_packets_{0};
    std::atomic<uint64_t> rx_packets_{0};
    std::atomic<size_t> active_sockets_{0};
    std::atomic<uint64_t> tcp_retransmits_{0};
};

} // namespace qiv::devices

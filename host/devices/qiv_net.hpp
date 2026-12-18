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
    uint32_t tcp_new_flows_per_sec = 64u;
    uint32_t tcp_new_flow_burst = 256u;
    uint32_t udp_new_flows_per_sec = 256u;
    uint32_t udp_new_flow_burst = 512u;
    uint32_t ipv6_rejects_per_sec = 64u;
    uint32_t ipv6_reject_burst = 128u;
    uint32_t guest_ip = 0x0A00020Fu;   // 10.0.2.15
    uint32_t gateway_ip = 0x0A000202u; // 10.0.2.2
    uint32_t dns_ip = 0x0A000203u;     // 10.0.2.3
    bool use_host_resolvers = true;    // D11: try host default-route IPv4 DNS first, then fallback_dns
    uint32_t fallback_dns = 0x01010101u; // 1.1.1.1 fallback
    uint16_t upstream_dns_port = 53u;
#if defined(QIV_ENABLE_TEST_HOOKS)
    // Test-only destination IPv4 alias forwarded to 127.0.0.1 ONLY when block_host_loopback == false.
    uint32_t test_loopback_alias_ip = 0u;
#endif
    std::array<uint8_t, 6> guest_mac{0x52u, 0x54u, 0x00u, 0x12u, 0x34u, 0x15u};
};

// Eviction priority order (lowest value is evicted first; LRU within the same class).
enum class NatFlowClass : uint8_t {
    Closed = 0,
    IdleUdp = 1,
    EmbryonicTcp = 2,
    ActiveUdp = 3,
    EstablishedTcp = 4,
};

struct NatFlowPolicyView {
    uint8_t proto = 0u;
    bool sock_valid = false;
    bool tcp_connected = false;
    bool guest_handshake_acked = false;
    bool closing = false;
    std::chrono::steady_clock::time_point last_active{};
};

[[nodiscard]] NatFlowClass classify_nat_flow(
    const NatFlowPolicyView& flow,
    std::chrono::steady_clock::time_point now) noexcept;

// Returns index of the least valuable flow (lowest class, then oldest last_active), or flows.size() if empty.
[[nodiscard]] size_t pick_nat_victim(
    std::span<const NatFlowPolicyView> flows,
    std::chrono::steady_clock::time_point now) noexcept;

// Overflow-safe steady-clock token bucket (rate_ per second == milli-tokens per ms).
class NatTokenBucket {
public:
    using TimePoint = std::chrono::steady_clock::time_point;

    constexpr NatTokenBucket(uint32_t per_second, uint32_t burst) noexcept
        : rate_(per_second),
          cap_milli_(static_cast<uint64_t>(burst) * 1000ULL),
          milli_(static_cast<uint64_t>(burst) * 1000ULL) {}

    [[nodiscard]] bool take(TimePoint now) noexcept {
        if (cap_milli_ < 1000ULL) {
            return false;
        }
        if (!initialized_) {
            last_ = now;
            initialized_ = true;
        } else if (now > last_) {
            const auto elapsed_ms = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(now - last_).count());
            if (rate_ > 0u && elapsed_ms > 0ULL) {
                const uint64_t max_ms = (cap_milli_ / rate_) + 1ULL;
                const uint64_t added = (elapsed_ms >= max_ms) ? cap_milli_ : (elapsed_ms * rate_);
                milli_ = (added >= cap_milli_ - milli_) ? cap_milli_ : (milli_ + added);
            }
            last_ = now;
        }
        if (milli_ < 1000ULL) {
            return false;
        }
        milli_ -= 1000ULL;
        return true;
    }

private:
    uint32_t rate_ = 0u;
    uint64_t cap_milli_ = 0ULL;
    uint64_t milli_ = 0ULL;
    TimePoint last_{};
    bool initialized_ = false;
};

struct PendingDnsQuery {
    uint16_t guest_txid = 0u;
    uint16_t upstream_txid = 0u;
    uint32_t guest_ip = 0u;
    uint16_t guest_port = 0u;
    uint32_t resolver_ip = 0u;
    uint16_t resolver_port = 53u;
    std::array<uint8_t, 32> question_hash{};
    std::chrono::steady_clock::time_point sent_at{};
};

// Computes canonical SHA-256 of the first DNS question (lowercase QNAME + QTYPE + QCLASS),
// or std::nullopt if the packet is malformed or contains compression pointer loops.
[[nodiscard]] std::optional<std::array<uint8_t, 32>> dns_question_hash(
    std::span<const uint8_t> dns_packet) noexcept;

// Accepts a DNS response only when sender, response bit, upstream txid, and question all match.
[[nodiscard]] bool dns_reply_matches(
    const PendingDnsQuery& query,
    uint32_t from_ip_host_order,
    uint16_t from_port,
    std::span<const uint8_t> reply) noexcept;

enum class EthFrameClass : uint8_t {
    Malformed = 0,
    Arp,
    Ipv4Icmp,
    Ipv4Udp,
    Ipv4Tcp,
    Ipv6,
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
    uint32_t ipv4_host_order);
// Pure frame validator & classifier (tests bounds, EtherType, IPv4 header length, and SSRF policy).
[[nodiscard]] EthFrameClass classify_guest_eth_frame(
    std::span<const uint8_t> eth_frame,
    const QivNetConfig& cfg = {},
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

    using ClockFn = std::function<std::chrono::steady_clock::time_point()>;

    [[nodiscard]] static std::expected<std::unique_ptr<QivNetDevice>, std::string> create(
        qiv::vmm::QivBus& bus,
        const QivNetConfig& cfg = {},
        HostAddressSet::EnumeratorFn host_addr_enumerator = {});

    // Hardware-independent in-memory constructor for deterministic unit testing of NAT flows.
    [[nodiscard]] static std::expected<std::unique_ptr<QivNetDevice>, std::string> create_for_test(
        std::span<uint8_t> ring_mem,
        std::span<uint8_t> aux_mem,
        const QivNetConfig& cfg = {},
        HostAddressSet::EnumeratorFn host_addr_enumerator = {},
        ClockFn clock_fn = {});

    void process_tx_frame_for_test(std::span<const uint8_t> frame);
    bool push_tx_frame_for_test(std::span<const uint8_t> frame);
    void poll_nat_for_test();
    [[nodiscard]] std::optional<std::vector<uint8_t>> pop_rx_frame_for_test();

    void start();
    void stop();

    // True after an unhandled worker exception cleanly shuts down this device without
    // terminating the VMM. A failed device remains down until VM restart (S4.6 / #20).
    [[nodiscard]] bool is_failed() const noexcept {
        return failed_.load(std::memory_order_acquire);
    }
#if defined(QIV_ENABLE_TEST_HOOKS)
    void set_worker_fault_for_test(bool throw_bad_alloc) noexcept {
        fault_inject_bad_alloc_.store(throw_bad_alloc, std::memory_order_release);
        if (throw_bad_alloc && bus_alloc_.doorbell_event != nullptr) {
            SetEvent(bus_alloc_.doorbell_event);
        }
    }
#endif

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
    [[nodiscard]] uint64_t evicted_flows() const noexcept {
        return evicted_flows_.load(std::memory_order_acquire);
    }
    [[nodiscard]] uint64_t budget_dropped_flows() const noexcept {
        return budget_dropped_flows_.load(std::memory_order_acquire);
    }
    [[nodiscard]] uint64_t dropped_dns_replies() const noexcept {
        return dropped_dns_replies_.load(std::memory_order_acquire);
    }
    [[nodiscard]] size_t pending_dns_queries() const noexcept {
        return pending_dns_queries_.load(std::memory_order_acquire);
    }
    [[nodiscard]] uint64_t rejected_ipv6_packets() const noexcept {
        return rejected_ipv6_packets_.load(std::memory_order_acquire);
    }
    [[nodiscard]] const std::array<uint8_t, 6>& guest_mac() const noexcept {
        return guest_mac_;
    }
    [[nodiscard]] const HostAddressSet& host_addresses() const noexcept {
        return host_addrs_;
    }
    void set_host_resolvers_for_test(std::vector<uint32_t> resolvers, bool ipv6_only = false) {
        host_addrs_.set_resolvers_for_test(std::move(resolvers), ipv6_only);
    }

private:
    struct NatKey {
        uint8_t proto = 0u;
        uint32_t guest_ip = 0u;
        uint16_t guest_port = 0u;
        uint32_t dst_ip = 0u;
        uint16_t dst_port = 0u;
        bool operator==(const NatKey&) const noexcept = default;
    };
    struct NatKeyHash {
        size_t operator()(const NatKey& k) const noexcept {
            const uint64_t a = (static_cast<uint64_t>(k.dst_ip) << 16) | k.dst_port;
            const uint64_t b = (static_cast<uint64_t>(k.guest_ip) << 16) | k.guest_port;
            const uint64_t c = (static_cast<uint64_t>(k.proto) * 0x9E3779B97F4A7C15ULL);
            return std::hash<uint64_t>{}(a ^ (b * 0xBF58476D1CE4E5B9ULL) ^ c);
        }
    };
    struct OpenDnsQuery {
        SOCKET sock = INVALID_SOCKET;
        PendingDnsQuery meta{};
        std::vector<uint32_t> resolvers;
        size_t resolver_idx = 0u;
        std::vector<uint8_t> raw_query;
        std::chrono::steady_clock::time_point attempt_sent_at{};
    };
    static constexpr size_t kMaxPendingDnsQueries = 128u;
    static constexpr auto kDnsAttemptTimeout = std::chrono::milliseconds(1500);
    static constexpr auto kDnsQueryTimeout = std::chrono::seconds(5);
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

#if defined(QIV_ENABLE_TEST_HOOKS)
    void maybe_inject_worker_fault();
#endif
    void worker_entry() noexcept;
    void worker_loop();
    void fail_device(const char* why) noexcept;
    void handle_tx_frame(std::span<const uint8_t> frame);
    void handle_arp(std::span<const uint8_t> frame) noexcept;
    void handle_ipv6(
        std::span<const uint8_t> frame,
        std::chrono::steady_clock::time_point now) noexcept;
    void handle_icmp(std::span<const uint8_t> frame, uint32_t src_ip, uint32_t dst_ip, size_t ihl);
    void handle_udp(std::span<const uint8_t> frame, uint32_t src_ip, uint32_t dst_ip, size_t ihl);
    void handle_dns_udp(
        std::span<const uint8_t> payload,
        uint32_t guest_ip,
        uint16_t guest_port,
        std::chrono::steady_clock::time_point now);
    [[nodiscard]] std::vector<uint32_t> build_dns_resolver_list();
    [[nodiscard]] bool send_dns_attempt(
        OpenDnsQuery& query,
        std::chrono::steady_clock::time_point now);
    void expire_dns_queries(std::chrono::steady_clock::time_point now);
    void send_udp_to_guest(
        uint32_t src_ip,
        uint32_t dst_ip,
        uint16_t src_port,
        uint16_t dst_port,
        std::span<const uint8_t> payload);
    void handle_dhcp(std::span<const uint8_t> payload, uint16_t src_port, uint16_t dst_port);
    void handle_tcp(std::span<const uint8_t> frame, uint32_t src_ip, uint32_t dst_ip, size_t ihl);
    [[nodiscard]] PollStatus poll_nat_sockets();
    void send_syn_ack(const NatFlow& flow);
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
        std::span<const uint8_t> payload);
    void push_rx_frame(std::span<const uint8_t> eth_frame) noexcept;
    void close_all_flows() noexcept;
    void evict_one_flow(std::chrono::steady_clock::time_point now);
    void update_active_socket_count() noexcept;

    [[nodiscard]] std::chrono::steady_clock::time_point clock_now() const {
        return clock_fn_ ? clock_fn_() : std::chrono::steady_clock::now();
    }

    qiv::vmm::QivBus* bus_ = nullptr;
    qiv::vmm::QivBusAllocation bus_alloc_{};
    QivNetConfig cfg_{};
    HostAddressSet host_addrs_;
    ClockFn clock_fn_;
    QivNetControlPage* ctrl_ = nullptr;
    std::optional<qiv::abi::SpscRingView> tx_ring_;
    std::optional<qiv::abi::SpscRingView> rx_ring_;

    std::array<uint8_t, 6> guest_mac_{0x52u, 0x54u, 0x00u, 0x12u, 0x34u, 0x15u};
    std::array<uint8_t, 6> gateway_mac_{0x52u, 0x54u, 0x00u, 0x12u, 0x34u, 0x02u};

    HANDLE stop_event_ = nullptr;
    HANDLE owned_doorbell_event_ = nullptr;
    WSAEVENT net_event_ = WSA_INVALID_EVENT;
    std::atomic<bool> stop_flag_{false};
    std::atomic<bool> failed_{false};
#if defined(QIV_ENABLE_TEST_HOOKS)
    std::atomic<bool> fault_inject_bad_alloc_{false};
#endif
    std::thread worker_thread_;
    bool wsa_started_ = false;
    uint32_t next_tcp_seq_ = 0x10000001u;
    uint16_t ip_id_ = 1u;

    std::unordered_map<NatKey, NatFlow, NatKeyHash> flows_;
    std::vector<OpenDnsQuery> pending_dns_;
    NatTokenBucket tcp_flow_bucket_{64u, 256u};
    NatTokenBucket udp_flow_bucket_{256u, 512u};
    NatTokenBucket ipv6_reject_bucket_{64u, 128u};
    std::atomic<uint64_t> dropped_ssrf_packets_{0};
    std::atomic<uint64_t> rejected_ipv6_packets_{0};
    std::atomic<uint64_t> tx_packets_{0};
    std::atomic<uint64_t> rx_packets_{0};
    std::atomic<size_t> active_sockets_{0};
    std::atomic<uint64_t> tcp_retransmits_{0};
    std::atomic<uint64_t> evicted_flows_{0};
    std::atomic<uint64_t> budget_dropped_flows_{0};
    std::atomic<uint64_t> dropped_dns_replies_{0};
    std::atomic<size_t> pending_dns_queries_{0};
    std::atomic<bool> logged_ipv6_only_dns_{false};
};

} // namespace qiv::devices

// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "devices/qiv_net.hpp"

#include <WS2tcpip.h>

#include <algorithm>
#include <cstring>

namespace qiv::devices {

namespace {

constexpr uint16_t kEtherTypeIpv4 = 0x0800u;
constexpr uint16_t kEtherTypeArp = 0x0806u;
constexpr uint8_t kIpProtoIcmp = 1u;
constexpr uint8_t kIpProtoTcp = 6u;
constexpr uint8_t kIpProtoUdp = 17u;

constexpr uint8_t kTcpFin = 0x01u;
constexpr uint8_t kTcpSyn = 0x02u;
constexpr uint8_t kTcpRst = 0x04u;
constexpr uint8_t kTcpPsh = 0x08u;
constexpr uint8_t kTcpAck = 0x10u;

[[nodiscard]] uint16_t rd_be16(const uint8_t* p) noexcept {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

[[nodiscard]] uint32_t rd_be32(const uint8_t* p) noexcept {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}

void wr_be16(uint8_t* p, uint16_t v) noexcept {
    p[0] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    p[1] = static_cast<uint8_t>(v & 0xFFu);
}

void wr_be32(uint8_t* p, uint32_t v) noexcept {
    p[0] = static_cast<uint8_t>((v >> 24) & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    p[2] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    p[3] = static_cast<uint8_t>(v & 0xFFu);
}

[[nodiscard]] uint16_t inet_checksum_fold(uint32_t sum) noexcept {
    while ((sum >> 16) != 0u) {
        sum = (sum & 0xFFFFu) + (sum >> 16);
    }
    return static_cast<uint16_t>(~sum & 0xFFFFu);
}

[[nodiscard]] uint32_t inet_checksum_partial(std::span<const uint8_t> data) noexcept {
    uint32_t sum = 0u;
    size_t i = 0u;
    for (; i + 1u < data.size(); i += 2u) {
        sum += (static_cast<uint32_t>(data[i]) << 8) | data[i + 1u];
    }
    if (i < data.size()) {
        sum += static_cast<uint32_t>(data[i]) << 8;
    }
    return sum;
}

[[nodiscard]] uint16_t transport_checksum(
    uint32_t src_ip,
    uint32_t dst_ip,
    uint8_t proto,
    std::span<const uint8_t> segment) noexcept {
    uint32_t sum = 0u;
    sum += (src_ip >> 16) & 0xFFFFu;
    sum += src_ip & 0xFFFFu;
    sum += (dst_ip >> 16) & 0xFFFFu;
    sum += dst_ip & 0xFFFFu;
    sum += proto;
    sum += static_cast<uint32_t>(segment.size());
    sum += inet_checksum_partial(segment);
    uint16_t csum = inet_checksum_fold(sum);
    if (proto == kIpProtoUdp && csum == 0u) {
        csum = 0xFFFFu; // RFC 768: 0x0000 means checksum omitted
    }
    return csum;
}

[[nodiscard]] uint64_t steady_now_ms() noexcept {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
}

enum class EgressRangeKind : uint8_t {
    AlwaysBlocked = 0,
    Loopback,
    PrivateLan,
};

struct EgressIpv4Range {
    uint32_t network;
    uint32_t mask;
    EgressRangeKind kind;
};

constexpr std::array<EgressIpv4Range, 10> kBlockedEgressIpv4Table{{
    {0x00000000u, 0xFF000000u, EgressRangeKind::AlwaysBlocked}, // 0.0.0.0/8 this-network
    {0x7F000000u, 0xFF000000u, EgressRangeKind::Loopback},      // 127.0.0.0/8 host loopback
    {0xA9FE0000u, 0xFFFF0000u, EgressRangeKind::AlwaysBlocked}, // 169.254.0.0/16 link-local & cloud metadata
    {0xE0000000u, 0xF0000000u, EgressRangeKind::AlwaysBlocked}, // 224.0.0.0/4 multicast
    {0xF0000000u, 0xF0000000u, EgressRangeKind::AlwaysBlocked}, // 240.0.0.0/4 reserved
    {0xFFFFFFFFu, 0xFFFFFFFFu, EgressRangeKind::AlwaysBlocked}, // 255.255.255.255/32 limited broadcast
    {0x0A000000u, 0xFF000000u, EgressRangeKind::PrivateLan},    // 10.0.0.0/8 RFC 1918
    {0xAC100000u, 0xFFF00000u, EgressRangeKind::PrivateLan},    // 172.16.0.0/12 RFC 1918
    {0xC0A80000u, 0xFFFF0000u, EgressRangeKind::PrivateLan},    // 192.168.0.0/16 RFC 1918
    {0x64400000u, 0xFFC00000u, EgressRangeKind::PrivateLan},    // 100.64.0.0/10 CGNAT
}};

[[nodiscard]] bool is_blocked_egress_table_impl(
    uint32_t ipv4_host_order,
    bool block_host_loopback,
    bool block_private_lan,
    const HostAddressSet* host_addrs) noexcept {
    for (const auto& entry : kBlockedEgressIpv4Table) {
        if ((ipv4_host_order & entry.mask) != entry.network) {
            continue;
        }
        if (entry.kind == EgressRangeKind::AlwaysBlocked) {
            return true;
        }
        if (entry.kind == EgressRangeKind::Loopback && block_host_loopback) {
            return true;
        }
        if (entry.kind == EgressRangeKind::PrivateLan && block_private_lan) {
            return true;
        }
    }
    if (host_addrs != nullptr && host_addrs->contains(ipv4_host_order)) {
        return true;
    }
    return false;
}

} // namespace

bool is_blocked_egress_ipv4(
    uint32_t ipv4_host_order,
    bool block_host_loopback,
    bool block_private_lan) noexcept {
    return is_blocked_egress_table_impl(
        ipv4_host_order, block_host_loopback, block_private_lan, nullptr);
}

bool is_blocked_egress_ipv4(
    const QivNetConfig& cfg,
    const HostAddressSet& host_addrs,
    uint32_t ipv4_host_order) noexcept {
    return is_blocked_egress_table_impl(
        ipv4_host_order, cfg.block_host_loopback, cfg.block_private_lan, &host_addrs);
}

NatFlowClass classify_nat_flow(
    const NatFlowPolicyView& flow,
    std::chrono::steady_clock::time_point now) noexcept {
    constexpr auto kUdpIdleThreshold = std::chrono::seconds(30);
    if (flow.proto == kIpProtoTcp) {
        if (!flow.sock_valid || flow.closing) {
            return NatFlowClass::Closed;
        }
        if (!flow.tcp_connected || !flow.guest_handshake_acked) {
            return NatFlowClass::EmbryonicTcp;
        }
        return NatFlowClass::EstablishedTcp;
    }
    if (!flow.sock_valid) {
        return NatFlowClass::Closed;
    }
    if (now >= flow.last_active && (now - flow.last_active) >= kUdpIdleThreshold) {
        return NatFlowClass::IdleUdp;
    }
    return NatFlowClass::ActiveUdp;
}

size_t pick_nat_victim(
    std::span<const NatFlowPolicyView> flows,
    std::chrono::steady_clock::time_point now) noexcept {
    if (flows.empty()) {
        return 0u;
    }
    size_t best_idx = 0u;
    NatFlowClass best_class = classify_nat_flow(flows[0], now);
    for (size_t i = 1u; i < flows.size(); ++i) {
        const NatFlowClass c = classify_nat_flow(flows[i], now);
        if (static_cast<uint8_t>(c) < static_cast<uint8_t>(best_class) ||
            (c == best_class && flows[i].last_active < flows[best_idx].last_active)) {
            best_idx = i;
            best_class = c;
        }
    }
    return best_idx;
}

std::optional<std::string> format_allowed_egress_ipv4(uint32_t ipv4_host_order) noexcept {
    if (is_blocked_egress_ipv4(ipv4_host_order, /*block_host_loopback=*/true, /*block_private_lan=*/true)) {
        return std::nullopt;
    }
    const unsigned a = static_cast<unsigned>((ipv4_host_order >> 24) & 0xFFu);
    const unsigned b = static_cast<unsigned>((ipv4_host_order >> 16) & 0xFFu);
    const unsigned c = static_cast<unsigned>((ipv4_host_order >> 8) & 0xFFu);
    const unsigned d = static_cast<unsigned>(ipv4_host_order & 0xFFu);
    char buf[20]{};
    std::snprintf(buf, sizeof(buf), "%u.%u.%u.%u", a, b, c, d);
    return std::string(buf);
}

EthFrameClass classify_guest_eth_frame(
    std::span<const uint8_t> eth_frame,
    bool block_host_loopback,
    bool block_private_lan,
    uint32_t gateway_ip,
    uint32_t dns_ip,
    uint32_t test_loopback_alias_ip,
    const HostAddressSet* host_addrs) noexcept {
    if (eth_frame.size() < 14u || eth_frame.size() > QIV_NET_MAX_FRAME) {
        return EthFrameClass::Malformed;
    }
    const uint16_t eth_type = rd_be16(eth_frame.data() + 12u);
    if (eth_type == kEtherTypeArp) {
        return eth_frame.size() >= 42u ? EthFrameClass::Arp : EthFrameClass::Malformed;
    }
    if (eth_type != kEtherTypeIpv4) {
        return EthFrameClass::Unsupported;
    }
    if (eth_frame.size() < 34u) {
        return EthFrameClass::Malformed;
    }
    const uint8_t ver_ihl = eth_frame[14u];
    const size_t ihl = static_cast<size_t>(ver_ihl & 0x0Fu) * 4u;
    if ((ver_ihl >> 4) != 4u || ihl < 20u || 14u + ihl > eth_frame.size()) {
        return EthFrameClass::Malformed;
    }
    const uint16_t total_len = rd_be16(eth_frame.data() + 16u);
    if (total_len < ihl || 14u + static_cast<size_t>(total_len) > eth_frame.size()) {
        return EthFrameClass::Malformed;
    }
    // Reject fragmented IPv4 packets (MF bit or non-zero fragment offset) before L4 parsing.
    const uint16_t frag_field = rd_be16(eth_frame.data() + 20u);
    if ((frag_field & 0x3FFFu) != 0u) {
        return EthFrameClass::Unsupported;
    }
    const size_t ip_end = 14u + static_cast<size_t>(total_len);
    const uint8_t proto = eth_frame[23u];
    const uint32_t dst_ip = rd_be32(eth_frame.data() + 30u);

    // Allow local broadcast DHCP (255.255.255.255 UDP port 67) before egress SSRF check.
    if (proto == kIpProtoUdp && 14u + ihl + 8u <= ip_end) {
        const uint16_t dst_port = rd_be16(eth_frame.data() + 14u + ihl + 2u);
        if (dst_ip == 0xFFFFFFFFu && dst_port == 67u) {
            return EthFrameClass::Ipv4Udp;
        }
    }
    // Allow virtual gateway/DNS (validated per-protocol in handle_icmp/udp/tcp) and
    // test-only loopback alias (strictly when block_host_loopback == false).
    const bool is_virtual_service = (dst_ip == gateway_ip || dst_ip == dns_ip);
    const bool is_test_alias = (!block_host_loopback &&
                                test_loopback_alias_ip != 0u &&
                                dst_ip == test_loopback_alias_ip);
    if (!is_virtual_service && !is_test_alias &&
        is_blocked_egress_table_impl(dst_ip, block_host_loopback, block_private_lan, host_addrs)) {
        return EthFrameClass::BlockedSsrf;
    }
    if (proto == kIpProtoIcmp) {
        return (14u + ihl + 8u <= ip_end) ? EthFrameClass::Ipv4Icmp : EthFrameClass::Malformed;
    }
    if (proto == kIpProtoUdp) {
        return (14u + ihl + 8u <= ip_end) ? EthFrameClass::Ipv4Udp : EthFrameClass::Malformed;
    }
    if (proto == kIpProtoTcp) {
        return (14u + ihl + 20u <= ip_end) ? EthFrameClass::Ipv4Tcp : EthFrameClass::Malformed;
    }
    return EthFrameClass::Unsupported;
}

QivNetDevice::~QivNetDevice() {
    stop();
    host_addrs_.stop_change_notifications();
    if (net_event_ != WSA_INVALID_EVENT) {
        WSACloseEvent(net_event_);
        net_event_ = WSA_INVALID_EVENT;
    }
    if (stop_event_ != nullptr) {
        CloseHandle(stop_event_);
        stop_event_ = nullptr;
    }
    if (wsa_started_) {
        WSACleanup();
        wsa_started_ = false;
    }
}

std::expected<std::unique_ptr<QivNetDevice>, std::string> QivNetDevice::create(
    qiv::vmm::QivBus& bus,
    const QivNetConfig& cfg,
    HostAddressSet::EnumeratorFn host_addr_enumerator) {
    auto dev = std::unique_ptr<QivNetDevice>(new QivNetDevice());
    if (host_addr_enumerator) {
        dev->host_addrs_.set_enumerator_for_test(std::move(host_addr_enumerator));
    }
    if (!dev->host_addrs_.refresh()) {
        return std::unexpected(
            "QivNetDevice::create: failed enumerating host IPv4 addresses: " +
            dev->host_addrs_.last_error());
    }

    auto bus_res = bus.register_device(
        QIV_DEV_NET,
        QIV_NET_RING_TOTAL_SIZE,
        QIV_NET_AUX_SIZE,
        0ULL);
    if (!bus_res.has_value()) {
        return std::unexpected(bus_res.error());
    }

    dev->bus_ = &bus;
    dev->bus_alloc_ = *bus_res;
    dev->cfg_ = cfg;
    dev->tcp_flow_bucket_ = NatTokenBucket(cfg.tcp_new_flows_per_sec, cfg.tcp_new_flow_burst);
    dev->udp_flow_bucket_ = NatTokenBucket(cfg.udp_new_flows_per_sec, cfg.udp_new_flow_burst);
    dev->guest_mac_ = cfg.guest_mac;
    dev->host_addrs_.start_change_notifications();

    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        return std::unexpected("QivNetDevice::create: WSAStartup failed");
    }
    dev->wsa_started_ = true;

    dev->stop_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    dev->net_event_ = WSACreateEvent();
    if (dev->stop_event_ == nullptr || dev->net_event_ == WSA_INVALID_EVENT) {
        return std::unexpected("QivNetDevice::create: failed creating wait events");
    }

    constexpr size_t kRingBytes = sizeof(QivRingHeader) + QIV_NET_RING_CAPACITY;
    if (!qiv::abi::SpscRingView::init(dev->bus_alloc_.ring_host_ptr + QIV_NET_TX_OFFSET, kRingBytes) ||
        !qiv::abi::SpscRingView::init(dev->bus_alloc_.ring_host_ptr + QIV_NET_RX_OFFSET, kRingBytes)) {
        return std::unexpected("QivNetDevice::create: failed initializing net SPSC rings");
    }
    auto tx = qiv::abi::SpscRingView::attach(dev->bus_alloc_.ring_host_ptr + QIV_NET_TX_OFFSET, kRingBytes);
    auto rx = qiv::abi::SpscRingView::attach(dev->bus_alloc_.ring_host_ptr + QIV_NET_RX_OFFSET, kRingBytes);
    if (!tx.has_value() || !rx.has_value()) {
        return std::unexpected("QivNetDevice::create: failed attaching net SPSC rings");
    }
    dev->tx_ring_.emplace(*tx);
    dev->rx_ring_.emplace(*rx);

    std::memset(dev->bus_alloc_.aux_host_ptr, 0, QIV_NET_AUX_SIZE);
    dev->ctrl_ = reinterpret_cast<QivNetControlPage*>(dev->bus_alloc_.aux_host_ptr);
    dev->ctrl_->magic = QIV_NET_MAGIC;
    dev->ctrl_->version = QIV_NET_VERSION;
    dev->ctrl_->tx_ring_offset = QIV_NET_TX_OFFSET;
    dev->ctrl_->tx_ring_size = static_cast<uint32_t>(kRingBytes);
    dev->ctrl_->rx_ring_offset = QIV_NET_RX_OFFSET;
    dev->ctrl_->rx_ring_size = static_cast<uint32_t>(kRingBytes);
    dev->ctrl_->mtu = QIV_NET_MTU;
    std::memcpy(dev->ctrl_->mac_addr, dev->guest_mac_.data(), dev->guest_mac_.size());
    std::atomic_ref<uint32_t>(dev->ctrl_->host_ready).store(1u, std::memory_order_release);

    return dev;
}

std::expected<std::unique_ptr<QivNetDevice>, std::string> QivNetDevice::create_for_test(
    std::span<uint8_t> ring_mem,
    std::span<uint8_t> aux_mem,
    const QivNetConfig& cfg,
    HostAddressSet::EnumeratorFn host_addr_enumerator,
    ClockFn clock_fn) {
    if (ring_mem.size() < QIV_NET_RING_TOTAL_SIZE || aux_mem.size() < QIV_NET_AUX_SIZE) {
        return std::unexpected("QivNetDevice::create_for_test: ring/aux buffer too small");
    }
    auto dev = std::unique_ptr<QivNetDevice>(new QivNetDevice());
    if (host_addr_enumerator) {
        dev->host_addrs_.set_enumerator_for_test(std::move(host_addr_enumerator));
    }
    if (!dev->host_addrs_.refresh()) {
        return std::unexpected(
            "QivNetDevice::create_for_test: failed enumerating host IPv4 addresses: " +
            dev->host_addrs_.last_error());
    }
    dev->cfg_ = cfg;
    dev->tcp_flow_bucket_ = NatTokenBucket(cfg.tcp_new_flows_per_sec, cfg.tcp_new_flow_burst);
    dev->udp_flow_bucket_ = NatTokenBucket(cfg.udp_new_flows_per_sec, cfg.udp_new_flow_burst);
    dev->guest_mac_ = cfg.guest_mac;
    dev->clock_fn_ = std::move(clock_fn);

    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        return std::unexpected("QivNetDevice::create_for_test: WSAStartup failed");
    }
    dev->wsa_started_ = true;

    dev->stop_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    dev->net_event_ = WSACreateEvent();
    if (dev->stop_event_ == nullptr || dev->net_event_ == WSA_INVALID_EVENT) {
        return std::unexpected("QivNetDevice::create_for_test: failed creating wait events");
    }

    constexpr size_t kRingBytes = sizeof(QivRingHeader) + QIV_NET_RING_CAPACITY;
    if (!qiv::abi::SpscRingView::init(ring_mem.data() + QIV_NET_TX_OFFSET, kRingBytes) ||
        !qiv::abi::SpscRingView::init(ring_mem.data() + QIV_NET_RX_OFFSET, kRingBytes)) {
        return std::unexpected("QivNetDevice::create_for_test: failed initializing net SPSC rings");
    }
    auto tx = qiv::abi::SpscRingView::attach(ring_mem.data() + QIV_NET_TX_OFFSET, kRingBytes);
    auto rx = qiv::abi::SpscRingView::attach(ring_mem.data() + QIV_NET_RX_OFFSET, kRingBytes);
    if (!tx.has_value() || !rx.has_value()) {
        return std::unexpected("QivNetDevice::create_for_test: failed attaching net SPSC rings");
    }
    dev->tx_ring_.emplace(*tx);
    dev->rx_ring_.emplace(*rx);

    std::memset(aux_mem.data(), 0, QIV_NET_AUX_SIZE);
    dev->ctrl_ = reinterpret_cast<QivNetControlPage*>(aux_mem.data());
    dev->ctrl_->magic = QIV_NET_MAGIC;
    dev->ctrl_->version = QIV_NET_VERSION;
    dev->ctrl_->tx_ring_offset = QIV_NET_TX_OFFSET;
    dev->ctrl_->tx_ring_size = static_cast<uint32_t>(kRingBytes);
    dev->ctrl_->rx_ring_offset = QIV_NET_RX_OFFSET;
    dev->ctrl_->rx_ring_size = static_cast<uint32_t>(kRingBytes);
    dev->ctrl_->mtu = QIV_NET_MTU;
    std::memcpy(dev->ctrl_->mac_addr, dev->guest_mac_.data(), dev->guest_mac_.size());
    std::atomic_ref<uint32_t>(dev->ctrl_->host_ready).store(1u, std::memory_order_release);
    return dev;
}

void QivNetDevice::process_tx_frame_for_test(std::span<const uint8_t> frame) {
    handle_tx_frame(frame);
}

void QivNetDevice::poll_nat_for_test() {
    (void)poll_nat_sockets();
}

std::optional<std::vector<uint8_t>> QivNetDevice::pop_rx_frame_for_test() {
    if (!rx_ring_.has_value()) {
        return std::nullopt;
    }
    QivNetFrameHeader hdr{};
    if (rx_ring_->readable_bytes() < sizeof(hdr)) {
        return std::nullopt;
    }
    if (rx_ring_->pop(std::as_writable_bytes(std::span<QivNetFrameHeader>(&hdr, 1u))) != sizeof(hdr)) {
        return std::nullopt;
    }
    if (hdr.frame_len == 0u || hdr.frame_len > QIV_NET_MAX_FRAME) {
        return std::nullopt;
    }
    std::vector<uint8_t> frame(hdr.frame_len, 0u);
    if (rx_ring_->pop(std::as_writable_bytes(std::span<uint8_t>(frame))) != hdr.frame_len) {
        return std::nullopt;
    }
    return frame;
}

void QivNetDevice::start() {
    if (worker_thread_.joinable()) {
        return;
    }
    stop_flag_.store(false, std::memory_order_release);
    ResetEvent(stop_event_);
    worker_thread_ = std::thread([this]() { worker_loop(); });
}

void QivNetDevice::stop() {
    stop_flag_.store(true, std::memory_order_release);
    if (stop_event_ != nullptr) {
        SetEvent(stop_event_);
    }
    if (worker_thread_.joinable()) {
        worker_thread_.join();
    }
    close_all_flows();
}

bool QivNetDevice::is_guest_ready() const noexcept {
    if (ctrl_ == nullptr) {
        return false;
    }
    return std::atomic_ref<uint32_t>(ctrl_->guest_ready).load(std::memory_order_acquire) != 0u;
}

void QivNetDevice::close_all_flows() noexcept {
    for (auto& [key, flow] : flows_) {
        if (flow.sock != INVALID_SOCKET) {
            closesocket(flow.sock);
            flow.sock = INVALID_SOCKET;
        }
    }
    flows_.clear();
    active_sockets_.store(0u, std::memory_order_release);
}

void QivNetDevice::evict_one_flow(std::chrono::steady_clock::time_point now) noexcept {
    if (flows_.empty()) {
        return;
    }
    auto make_view = [](const NatFlow& f) noexcept -> NatFlowPolicyView {
        return NatFlowPolicyView{
            .proto = f.proto,
            .sock_valid = (f.sock != INVALID_SOCKET),
            .tcp_connected = f.tcp_connected,
            .guest_handshake_acked = f.guest_handshake_acked,
            .closing = f.closing_time_wait || f.host_fin_sent || f.guest_fin_received || f.sock_remote_closed,
            .last_active = f.last_active,
        };
    };

    auto victim_it = flows_.end();
    NatFlowClass victim_class = NatFlowClass::EstablishedTcp;
    for (auto it = flows_.begin(); it != flows_.end(); ++it) {
        const NatFlowClass c = classify_nat_flow(make_view(it->second), now);
        if (victim_it == flows_.end() ||
            static_cast<uint8_t>(c) < static_cast<uint8_t>(victim_class) ||
            (c == victim_class && it->second.last_active < victim_it->second.last_active)) {
            victim_it = it;
            victim_class = c;
        }
    }
    if (victim_it == flows_.end()) {
        return;
    }

    NatFlow& victim = victim_it->second;
    if (victim.proto == kIpProtoTcp && !victim.closing_time_wait) {
        send_tcp_packet(
            victim.dst_ip,
            victim.guest_ip,
            victim.dst_port,
            victim.guest_port,
            victim.host_seq,
            victim.guest_next_seq,
            kTcpRst | kTcpAck,
            0u,
            {},
            {});
    }
    if (victim.sock != INVALID_SOCKET) {
        closesocket(victim.sock);
        victim.sock = INVALID_SOCKET;
    }
    flows_.erase(victim_it);
    evicted_flows_.fetch_add(1u, std::memory_order_relaxed);
    update_active_socket_count();
}

void QivNetDevice::update_active_socket_count() noexcept {
    size_t live = 0u;
    for (const auto& [k, f] : flows_) {
        if (f.sock != INVALID_SOCKET) {
            ++live;
        }
    }
    active_sockets_.store(live, std::memory_order_release);
}

void QivNetDevice::push_rx_frame(std::span<const uint8_t> eth_frame) noexcept {
    if (!rx_ring_.has_value() || eth_frame.empty() || eth_frame.size() > QIV_NET_MAX_FRAME) {
        return;
    }
    std::array<uint8_t, sizeof(QivNetFrameHeader) + QIV_NET_MAX_FRAME> pkt{};
    QivNetFrameHeader hdr{};
    hdr.frame_len = static_cast<uint32_t>(eth_frame.size());
    std::memcpy(pkt.data(), &hdr, sizeof(hdr));
    std::memcpy(pkt.data() + sizeof(hdr), eth_frame.data(), eth_frame.size());

    bool unused = false;
    if (rx_ring_->push(
            std::as_bytes(std::span<const uint8_t>(pkt.data(), sizeof(hdr) + eth_frame.size())),
            unused)) {
        const uint64_t rxc = rx_packets_.fetch_add(1u, std::memory_order_relaxed) + 1u;
        std::atomic_ref<uint64_t>(ctrl_->rx_packets).store(rxc, std::memory_order_release);
        if (std::atomic_ref<uint32_t>(ctrl_->host_irq_pending).exchange(1u, std::memory_order_acq_rel) == 0u &&
            bus_ != nullptr) {
            bus_->raise_device_irq(bus_alloc_.slot);
        }
    }
}

void QivNetDevice::handle_arp(std::span<const uint8_t> frame) noexcept {
    const uint16_t op = rd_be16(frame.data() + 20u);
    if (op != 1u) {
        return; // Only reply to ARP requests
    }
    const uint32_t target_ip = rd_be32(frame.data() + 38u);
    if (target_ip != cfg_.gateway_ip && target_ip != cfg_.dns_ip) {
        return;
    }
    std::array<uint8_t, 42> rsp{};
    std::memcpy(rsp.data() + 0u, frame.data() + 6u, 6u);      // dst = requester MAC
    std::memcpy(rsp.data() + 6u, gateway_mac_.data(), 6u);    // src = gateway MAC
    wr_be16(rsp.data() + 12u, kEtherTypeArp);
    wr_be16(rsp.data() + 14u, 1u);                            // Ethernet
    wr_be16(rsp.data() + 16u, kEtherTypeIpv4);
    rsp[18u] = 6u;
    rsp[19u] = 4u;
    wr_be16(rsp.data() + 20u, 2u);                            // ARP reply
    std::memcpy(rsp.data() + 22u, gateway_mac_.data(), 6u);   // sender MAC
    wr_be32(rsp.data() + 28u, target_ip);                     // sender IP
    std::memcpy(rsp.data() + 32u, frame.data() + 22u, 6u);    // target MAC
    std::memcpy(rsp.data() + 38u, frame.data() + 28u, 4u);    // target IP
    push_rx_frame(rsp);
}

void QivNetDevice::handle_icmp(
    std::span<const uint8_t> frame,
    uint32_t src_ip,
    uint32_t dst_ip,
    size_t ihl) noexcept {
    if (dst_ip != cfg_.gateway_ip) {
        return; // Only answer local gateway ICMP echo
    }
    const size_t icmp_off = 14u + ihl;
    const uint16_t total_len = rd_be16(frame.data() + 16u);
    if (total_len < ihl + 8u || 14u + total_len > frame.size()) {
        return;
    }
    if (frame[icmp_off] != 8u) { // ICMP Echo Request
        return;
    }
    std::vector<uint8_t> rsp(frame.begin(), frame.begin() + 14u + total_len);
    std::memcpy(rsp.data() + 0u, frame.data() + 6u, 6u);
    std::memcpy(rsp.data() + 6u, gateway_mac_.data(), 6u);
    wr_be32(rsp.data() + 26u, dst_ip);
    wr_be32(rsp.data() + 30u, src_ip);
    rsp[24u] = 0u;
    rsp[25u] = 0u;
    wr_be16(rsp.data() + 24u, inet_checksum_fold(inet_checksum_partial(std::span<const uint8_t>(rsp.data() + 14u, ihl))));
    rsp[icmp_off] = 0u; // ICMP Echo Reply
    rsp[icmp_off + 2u] = 0u;
    rsp[icmp_off + 3u] = 0u;
    const size_t icmp_len = static_cast<size_t>(total_len) - ihl;
    wr_be16(rsp.data() + icmp_off + 2u,
            inet_checksum_fold(inet_checksum_partial(std::span<const uint8_t>(rsp.data() + icmp_off, icmp_len))));
    push_rx_frame(rsp);
}

void QivNetDevice::handle_dhcp(std::span<const uint8_t> payload, uint16_t src_port, uint16_t /*dst_port*/) noexcept {
    if (payload.size() < 244u || payload[0] != 1u /*BOOTREQUEST*/) {
        return;
    }
    if (rd_be32(payload.data() + 236u) != 0x63825363u) { // DHCP magic cookie
        return;
    }
    uint8_t msg_type = 0u;
    for (size_t i = 240u; i + 2u < payload.size();) {
        const uint8_t opt = payload[i++];
        if (opt == 255u) { break; }
        if (opt == 0u) { continue; }
        const uint8_t len = payload[i++];
        if (i + len > payload.size()) { break; }
        if (opt == 53u && len >= 1u) {
            msg_type = payload[i];
        }
        i += len;
    }
    if (msg_type != 1u /*DISCOVER*/ && msg_type != 3u /*REQUEST*/) {
        return;
    }

    std::vector<uint8_t> dhcp(300u, 0u);
    dhcp[0] = 2u; // BOOTREPLY
    dhcp[1] = 1u; // Ethernet
    dhcp[2] = 6u; // MAC len
    std::memcpy(dhcp.data() + 4u, payload.data() + 4u, 4u);    // xid
    std::memcpy(dhcp.data() + 10u, payload.data() + 10u, 2u);  // echo flags (RFC 2131)
    wr_be32(dhcp.data() + 16u, cfg_.guest_ip);                 // yiaddr
    wr_be32(dhcp.data() + 20u, cfg_.gateway_ip);               // siaddr
    std::memcpy(dhcp.data() + 28u, payload.data() + 28u, 16u); // chaddr
    wr_be32(dhcp.data() + 236u, 0x63825363u);

    const uint32_t broadcast_ip = (cfg_.guest_ip & 0xFFFFFF00u) | 0x000000FFu;
    size_t o = 240u;
    dhcp[o++] = 53u; dhcp[o++] = 1u; dhcp[o++] = (msg_type == 1u) ? 2u /*OFFER*/ : 5u /*ACK*/;
    dhcp[o++] = 54u; dhcp[o++] = 4u; wr_be32(dhcp.data() + o, cfg_.gateway_ip); o += 4u;
    dhcp[o++] = 51u; dhcp[o++] = 4u; wr_be32(dhcp.data() + o, 86400u); o += 4u;
    dhcp[o++] = 58u; dhcp[o++] = 4u; wr_be32(dhcp.data() + o, 43200u); o += 4u;
    dhcp[o++] = 59u; dhcp[o++] = 4u; wr_be32(dhcp.data() + o, 75600u); o += 4u;
    dhcp[o++] = 1u;  dhcp[o++] = 4u; wr_be32(dhcp.data() + o, 0xFFFFFF00u); o += 4u;
    dhcp[o++] = 28u; dhcp[o++] = 4u; wr_be32(dhcp.data() + o, broadcast_ip); o += 4u;
    dhcp[o++] = 3u;  dhcp[o++] = 4u; wr_be32(dhcp.data() + o, cfg_.gateway_ip); o += 4u;
    dhcp[o++] = 6u;  dhcp[o++] = 4u; wr_be32(dhcp.data() + o, cfg_.dns_ip); o += 4u;
    dhcp[o++] = 26u; dhcp[o++] = 2u; wr_be16(dhcp.data() + o, static_cast<uint16_t>(QIV_NET_MTU)); o += 2u;
    dhcp[o++] = 255u;

    const uint16_t dhcp_flags = rd_be16(payload.data() + 10u);
    const bool reply_broadcast = (dhcp_flags & 0x8000u) != 0u;
    const uint32_t reply_dst_ip = reply_broadcast ? 0xFFFFFFFFu : cfg_.guest_ip;
    const size_t udp_len = 8u + dhcp.size();
    const size_t ip_len = 20u + udp_len;
    std::vector<uint8_t> eth(14u + ip_len, 0u);
    if (reply_broadcast) {
        std::memset(eth.data() + 0u, 0xFF, 6u);
    } else {
        std::memcpy(eth.data() + 0u, payload.data() + 28u, 6u);
    }
    std::memcpy(eth.data() + 6u, gateway_mac_.data(), 6u);
    wr_be16(eth.data() + 12u, kEtherTypeIpv4);
    eth[14u] = 0x45u;
    wr_be16(eth.data() + 16u, static_cast<uint16_t>(ip_len));
    wr_be16(eth.data() + 18u, ip_id_++);
    eth[22u] = 64u;
    eth[23u] = kIpProtoUdp;
    wr_be32(eth.data() + 26u, cfg_.gateway_ip);
    wr_be32(eth.data() + 30u, reply_dst_ip);
    wr_be16(eth.data() + 24u, inet_checksum_fold(inet_checksum_partial(std::span<const uint8_t>(eth.data() + 14u, 20u))));
    wr_be16(eth.data() + 34u, 67u);
    wr_be16(eth.data() + 36u, src_port);
    wr_be16(eth.data() + 38u, static_cast<uint16_t>(udp_len));
    std::memcpy(eth.data() + 42u, dhcp.data(), dhcp.size());
    wr_be16(eth.data() + 40u, transport_checksum(cfg_.gateway_ip, reply_dst_ip, kIpProtoUdp, std::span<const uint8_t>(eth.data() + 34u, udp_len)));
    push_rx_frame(eth);
}

void QivNetDevice::handle_udp(
    std::span<const uint8_t> frame,
    uint32_t src_ip,
    uint32_t dst_ip,
    size_t ihl) noexcept {
    const size_t udp_off = 14u + ihl;
    const size_t ip_end = 14u + static_cast<size_t>(rd_be16(frame.data() + 16u));
    const uint16_t src_port = rd_be16(frame.data() + udp_off);
    const uint16_t dst_port = rd_be16(frame.data() + udp_off + 2u);
    const uint16_t udp_len = rd_be16(frame.data() + udp_off + 4u);
    if (udp_len < 8u || udp_off + udp_len > ip_end || ip_end > frame.size()) {
        return;
    }
    const auto payload = frame.subspan(udp_off + 8u, static_cast<size_t>(udp_len) - 8u);
    if (dst_port == 67u) {
        handle_dhcp(payload, src_port, dst_port);
        return;
    }

    const bool is_dns_proxy = (dst_ip == cfg_.dns_ip && dst_port == 53u);
    if (!is_dns_proxy && (dst_ip == cfg_.gateway_ip || dst_ip == cfg_.dns_ip)) {
        dropped_ssrf_packets_.fetch_add(1u, std::memory_order_relaxed);
        return;
    }
    const uint32_t real_dst_ip = is_dns_proxy ? cfg_.upstream_dns : dst_ip;
    if ((!is_dns_proxy && is_blocked_egress_ipv4(cfg_, host_addrs_, dst_ip)) ||
        is_blocked_egress_ipv4(cfg_, host_addrs_, real_dst_ip)) {
        dropped_ssrf_packets_.fetch_add(1u, std::memory_order_relaxed);
        return;
    }

    const auto now = clock_now();
    const NatKey key{kIpProtoUdp, src_port, dst_ip, dst_port};
    auto it = flows_.find(key);
    if (it == flows_.end()) {
        if (!udp_flow_bucket_.take(now)) {
            budget_dropped_flows_.fetch_add(1u, std::memory_order_relaxed);
            std::atomic_ref<uint64_t>(ctrl_->dropped_packets).fetch_add(1u, std::memory_order_relaxed);
            return;
        }
        if (cfg_.max_nat_sockets == 0u) {
            return;
        }
        if (flows_.size() >= cfg_.max_nat_sockets) {
            evict_one_flow(now);
        }
        SOCKET s = WSASocketW(
            AF_INET, SOCK_DGRAM, IPPROTO_UDP, nullptr, 0,
            WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
        if (s == INVALID_SOCKET) {
            return;
        }
        u_long nb = 1u;
        (void)ioctlsocket(s, FIONBIO, &nb);
        (void)WSAEventSelect(s, net_event_, FD_READ);
        NatFlow flow{};
        flow.sock = s;
        flow.guest_ip = src_ip;
        flow.guest_port = src_port;
        flow.dst_ip = dst_ip;
        flow.dst_port = dst_port;
        flow.proto = kIpProtoUdp;
        flow.last_active = now;
        it = flows_.emplace(key, flow).first;
        update_active_socket_count();
    }

    it->second.last_active = now;
    sockaddr_in dst_addr{};
    dst_addr.sin_family = AF_INET;
    dst_addr.sin_addr.s_addr = htonl(real_dst_ip);
    dst_addr.sin_port = htons(dst_port);
    (void)sendto(
        it->second.sock,
        reinterpret_cast<const char*>(payload.data()),
        static_cast<int>(payload.size()),
        0,
        reinterpret_cast<const sockaddr*>(&dst_addr),
        sizeof(dst_addr));
}

void QivNetDevice::send_syn_ack(const NatFlow& flow) noexcept {
    if (flow.peer_has_wscale) {
        // MSS = 1400 (0x0578), NOP, WSCALE = 4 (8 bytes total -> 28-byte TCP header).
        const std::array<uint8_t, 8> opts{
            2u, 4u, 0x05u, 0x78u,
            1u, 3u, 3u, NatFlow::kHostWindowScale,
        };
        send_tcp_packet(
            flow.dst_ip, flow.guest_ip, flow.dst_port, flow.guest_port,
            flow.syn_ack_seq, flow.guest_next_seq, kTcpSyn | kTcpAck,
            65535u, opts, {});
    } else {
        const std::array<uint8_t, 4> opts{2u, 4u, 0x05u, 0x78u};
        send_tcp_packet(
            flow.dst_ip, flow.guest_ip, flow.dst_port, flow.guest_port,
            flow.syn_ack_seq, flow.guest_next_seq, kTcpSyn | kTcpAck,
            65535u, opts, {});
    }
}

void QivNetDevice::send_tcp_packet(
    uint32_t src_ip,
    uint32_t dst_ip,
    uint16_t src_port,
    uint16_t dst_port,
    uint32_t seq,
    uint32_t ack,
    uint8_t flags,
    uint16_t window_field,
    std::span<const uint8_t> options,
    std::span<const uint8_t> payload) noexcept {
    if ((options.size() % 4u) != 0u || options.size() > 40u) {
        return;
    }
    const size_t tcp_hdr_len = 20u + options.size();
    const size_t tcp_len = tcp_hdr_len + payload.size();
    const size_t ip_len = 20u + tcp_len;
    if (14u + ip_len > QIV_NET_MAX_FRAME) {
        return;
    }
    std::vector<uint8_t> eth(14u + ip_len, 0u);
    std::memcpy(eth.data() + 0u, guest_mac_.data(), 6u);
    std::memcpy(eth.data() + 6u, gateway_mac_.data(), 6u);
    wr_be16(eth.data() + 12u, kEtherTypeIpv4);
    eth[14u] = 0x45u;
    wr_be16(eth.data() + 16u, static_cast<uint16_t>(ip_len));
    wr_be16(eth.data() + 18u, ip_id_++);
    eth[22u] = 64u;
    eth[23u] = kIpProtoTcp;
    wr_be32(eth.data() + 26u, src_ip);
    wr_be32(eth.data() + 30u, dst_ip);
    wr_be16(eth.data() + 24u, inet_checksum_fold(inet_checksum_partial(std::span<const uint8_t>(eth.data() + 14u, 20u))));

    uint8_t* tcp = eth.data() + 34u;
    wr_be16(tcp + 0u, src_port);
    wr_be16(tcp + 2u, dst_port);
    wr_be32(tcp + 4u, seq);
    wr_be32(tcp + 8u, ack);
    tcp[12u] = static_cast<uint8_t>((tcp_hdr_len / 4u) << 4);
    tcp[13u] = flags;
    wr_be16(tcp + 14u, window_field);
    if (!options.empty()) {
        std::memcpy(tcp + 20u, options.data(), options.size());
    }
    if (!payload.empty()) {
        std::memcpy(tcp + tcp_hdr_len, payload.data(), payload.size());
    }
    wr_be16(tcp + 16u, transport_checksum(src_ip, dst_ip, kIpProtoTcp, std::span<const uint8_t>(tcp, tcp_len)));
    push_rx_frame(eth);
}

void QivNetDevice::handle_tcp(
    std::span<const uint8_t> frame,
    uint32_t src_ip,
    uint32_t dst_ip,
    size_t ihl) noexcept {
    const size_t tcp_off = 14u + ihl;
    const uint16_t total_len = rd_be16(frame.data() + 16u);
    if (total_len < ihl + 20u || 14u + total_len > frame.size()) {
        return;
    }
    const uint8_t* tcp = frame.data() + tcp_off;
    const size_t data_off = static_cast<size_t>((tcp[12u] >> 4) & 0x0Fu) * 4u;
    if (data_off < 20u || tcp_off + data_off > 14u + static_cast<size_t>(total_len)) {
        return;
    }
    const uint16_t src_port = rd_be16(tcp + 0u);
    const uint16_t dst_port = rd_be16(tcp + 2u);
    const uint32_t seq = rd_be32(tcp + 4u);
    const uint32_t ack_num = rd_be32(tcp + 8u);
    const uint8_t flags = tcp[13u];
    const uint16_t raw_wnd = rd_be16(tcp + 14u);
    const size_t payload_len = (14u + static_cast<size_t>(total_len)) - (tcp_off + data_off);
    const auto payload = frame.subspan(tcp_off + data_off, payload_len);

    // Reject Android opportunistic Private DNS (DoT port 853) on our virtual DNS proxy immediately
    // with TCP RST|ACK so DnsResolver falls back to plain DNS (port 53) without waiting on timeouts.
    if (dst_ip == cfg_.dns_ip && dst_port == 853u) {
        if ((flags & kTcpSyn) != 0u) {
            send_tcp_packet(dst_ip, src_ip, dst_port, src_port, 0u, seq + 1u, kTcpRst | kTcpAck, 0u, {}, {});
        }
        return;
    }

    const bool is_dns_proxy = (dst_ip == cfg_.dns_ip && dst_port == 53u);
    if (!is_dns_proxy && (dst_ip == cfg_.gateway_ip || dst_ip == cfg_.dns_ip)) {
        dropped_ssrf_packets_.fetch_add(1u, std::memory_order_relaxed);
        return;
    }
    uint32_t real_dst_ip = is_dns_proxy ? cfg_.upstream_dns : dst_ip;
    const bool is_test_alias = (!cfg_.block_host_loopback &&
                                cfg_.test_loopback_alias_ip != 0u &&
                                dst_ip == cfg_.test_loopback_alias_ip);
    if (is_test_alias) {
        real_dst_ip = 0x7F000001u;
    }
    if ((!is_dns_proxy && !is_test_alias && is_blocked_egress_ipv4(cfg_, host_addrs_, dst_ip)) ||
        (!is_test_alias && is_blocked_egress_ipv4(cfg_, host_addrs_, real_dst_ip))) {
        dropped_ssrf_packets_.fetch_add(1u, std::memory_order_relaxed);
        return;
    }

    const NatKey key{kIpProtoTcp, src_port, dst_ip, dst_port};
    if ((flags & kTcpRst) != 0u) {
        if (auto it = flows_.find(key); it != flows_.end()) {
            if (it->second.sock != INVALID_SOCKET) {
                closesocket(it->second.sock);
            }
            flows_.erase(it);
            update_active_socket_count();
        }
        return;
    }

    const auto now = clock_now();
    constexpr size_t kMinRxHeadroom = sizeof(QivNetFrameHeader) + 14u + 20u + 20u + 1400u;
    const uint64_t now_ms = steady_now_ms();
    auto it = flows_.find(key);
    if ((flags & kTcpSyn) != 0u && (flags & kTcpAck) == 0u) {
        if (it != flows_.end()) {
            if (!it->second.closing_time_wait &&
                !it->second.tcp_connected &&
                seq + 1u == it->second.guest_next_seq) {
                it->second.last_active = now;
                return; // Benign SYN retransmit while non-blocking connect() is still in progress
            }
            if (!it->second.closing_time_wait &&
                it->second.tcp_connected &&
                !it->second.guest_handshake_acked &&
                seq + 1u == it->second.guest_next_seq) {
                send_syn_ack(it->second);
                return;
            }
            if (it->second.sock != INVALID_SOCKET) {
                closesocket(it->second.sock);
            }
            flows_.erase(it);
            update_active_socket_count();
        }
        if (!tcp_flow_bucket_.take(now)) {
            budget_dropped_flows_.fetch_add(1u, std::memory_order_relaxed);
            std::atomic_ref<uint64_t>(ctrl_->dropped_packets).fetch_add(1u, std::memory_order_relaxed);
            return;
        }
        if (cfg_.max_nat_sockets == 0u) {
            return;
        }
        if (flows_.size() >= cfg_.max_nat_sockets) {
            evict_one_flow(now);
        }
        SOCKET s = WSASocketW(
            AF_INET, SOCK_STREAM, IPPROTO_TCP, nullptr, 0,
            WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
        if (s == INVALID_SOCKET) {
            send_tcp_packet(dst_ip, src_ip, dst_port, src_port, 0u, seq + 1u, kTcpRst | kTcpAck, 0u, {}, {});
            return;
        }
        u_long nb = 1u;
        (void)ioctlsocket(s, FIONBIO, &nb);
        (void)WSAEventSelect(s, net_event_, FD_CONNECT | FD_READ | FD_WRITE | FD_CLOSE);

        sockaddr_in dst_addr{};
        dst_addr.sin_family = AF_INET;
        dst_addr.sin_addr.s_addr = htonl(real_dst_ip);
        dst_addr.sin_port = htons(dst_port);
        const int rc = connect(s, reinterpret_cast<const sockaddr*>(&dst_addr), sizeof(dst_addr));
        if (rc == SOCKET_ERROR && WSAGetLastError() != WSAEWOULDBLOCK) {
            closesocket(s);
            send_tcp_packet(dst_ip, src_ip, dst_port, src_port, 0u, seq + 1u, kTcpRst | kTcpAck, 0u, {}, {});
            return;
        }

        const TcpParsedOptions syn_opts = (data_off > 20u)
            ? parse_tcp_options(std::span<const uint8_t>(tcp + 20u, data_off - 20u))
            : TcpParsedOptions{};

        NatFlow flow{};
        flow.sock = s;
        flow.guest_ip = src_ip;
        flow.guest_port = src_port;
        flow.dst_ip = dst_ip;
        flow.dst_port = dst_port;
        flow.proto = kIpProtoTcp;
        flow.tcp_connected = (rc == 0);
        flow.syn_ack_seq = next_tcp_seq_;
        flow.host_seq = next_tcp_seq_;
        next_tcp_seq_ += 65536u;
        flow.guest_next_seq = seq + 1u;
        flow.peer_mss = syn_opts.mss;
        flow.peer_has_wscale = syn_opts.has_wscale;
        flow.peer_wscale = syn_opts.has_wscale ? syn_opts.wscale : 0u;
        flow.host_wscale = syn_opts.has_wscale ? NatFlow::kHostWindowScale : 0u;
        flow.peer_wnd = static_cast<uint32_t>(raw_wnd); // RFC 7323: SYN window is unscaled
        flow.last_active = now;
        if (flow.tcp_connected) {
            send_syn_ack(flow);
            flow.host_seq += 1u;
            flow.send_win.reset(flow.host_seq, flow.peer_wnd);
        }
        flows_.emplace(key, std::move(flow));
        update_active_socket_count();
        return;
    }

    if (it == flows_.end()) {
        return;
    }
    auto& flow = it->second;
    if (flow.closing_time_wait) {
        if ((flags & kTcpFin) != 0u) {
            // Re-ACK retransmitted guest FIN cleanly during TIME_WAIT.
            send_tcp_packet(
                dst_ip, src_ip, dst_port, src_port,
                flow.host_seq, flow.guest_next_seq, kTcpAck,
                flow.host_advertised_window(), {}, {});
        }
        return;
    }
    flow.last_active = now;

    if ((flags & kTcpAck) != 0u && flow.tcp_connected) {
        if (!flow.guest_handshake_acked && tcp_seq_le(flow.syn_ack_seq + 1u, ack_num)) {
            flow.guest_handshake_acked = true;
        }
        flow.peer_wnd = static_cast<uint32_t>(raw_wnd) << flow.peer_wscale;
        const bool is_pure_ack = payload.empty() && ((flags & kTcpFin) == 0u);
        const auto ack_act = flow.send_win.on_ack(ack_num, flow.peer_wnd, now_ms, is_pure_ack);
        if (ack_act.kind == TcpAckAction::Kind::FastRetransmit &&
            ack_act.segment != nullptr &&
            rx_ring_->writable_bytes() >= kMinRxHeadroom) {
            const uint8_t rtx_flags = ack_act.segment->is_fin ? (kTcpFin | kTcpAck) : (kTcpPsh | kTcpAck);
            send_tcp_packet(
                flow.dst_ip, flow.guest_ip, flow.dst_port, flow.guest_port,
                ack_act.segment->seq, flow.guest_next_seq, rtx_flags,
                flow.host_advertised_window(), {}, ack_act.segment->payload);
            tcp_retransmits_.fetch_add(1u, std::memory_order_relaxed);
        }
    }

    if (!payload.empty() && flow.tcp_connected && !flow.guest_fin_received) {
        size_t overlap = 0u;
        bool in_order = (seq == flow.guest_next_seq);
        if (!in_order && tcp_seq_lt(seq, flow.guest_next_seq)) {
            const uint32_t diff = flow.guest_next_seq - seq;
            if (diff < payload.size()) {
                overlap = static_cast<size_t>(diff);
                in_order = true;
            }
        }
        if (in_order) {
            const auto eff = payload.subspan(overlap);
            const size_t rem = flow.tx_pending_remaining();
            const size_t avail = (NatFlow::kMaxTxPendingBytes > rem) ? (NatFlow::kMaxTxPendingBytes - rem) : 0u;
            const size_t to_accept = std::min(eff.size(), avail);
            if (to_accept > 0u) {
                if (rem == 0u) {
                    const int sent = send(
                        flow.sock,
                        reinterpret_cast<const char*>(eff.data()),
                        static_cast<int>(to_accept),
                        0);
                    if (sent > 0) {
                        const size_t sent_sz = static_cast<size_t>(sent);
                        if (sent_sz < to_accept) {
                            flow.append_tx_pending(eff.subspan(sent_sz, to_accept - sent_sz));
                        }
                    } else if (WSAGetLastError() == WSAEWOULDBLOCK) {
                        flow.append_tx_pending(eff.subspan(0u, to_accept));
                    } else {
                        send_tcp_packet(dst_ip, src_ip, dst_port, src_port,
                                        flow.host_seq, flow.guest_next_seq, kTcpRst | kTcpAck, 0u, {}, {});
                        closesocket(flow.sock);
                        flows_.erase(it);
                        update_active_socket_count();
                        return;
                    }
                } else {
                    flow.append_tx_pending(eff.subspan(0u, to_accept));
                }
                flow.guest_next_seq += static_cast<uint32_t>(to_accept);
                send_tcp_packet(
                    dst_ip, src_ip, dst_port, src_port,
                    flow.host_seq, flow.guest_next_seq, kTcpAck,
                    flow.host_advertised_window(), {}, {});
            } else {
                // TX queue full: advertise zero window so guest pauses until FD_WRITE drains.
                send_tcp_packet(
                    dst_ip, src_ip, dst_port, src_port,
                    flow.host_seq, flow.guest_next_seq, kTcpAck,
                    0u, {}, {});
            }
        } else {
            // Re-ACK expected sequence number on guest retransmit/out-of-order segment without duplicating data.
            send_tcp_packet(
                dst_ip, src_ip, dst_port, src_port,
                flow.host_seq, flow.guest_next_seq, kTcpAck,
                flow.host_advertised_window(), {}, {});
        }
    }

    if ((flags & kTcpFin) != 0u && !flow.guest_fin_received &&
        seq + static_cast<uint32_t>(payload.size()) == flow.guest_next_seq) {
        flow.guest_next_seq += 1u;
        flow.guest_fin_received = true;
        if (flow.tx_pending_remaining() == 0u) {
            (void)shutdown(flow.sock, SD_SEND);
        } else {
            flow.pending_shutdown_send = true;
        }
        send_tcp_packet(
            dst_ip, src_ip, dst_port, src_port,
            flow.host_seq, flow.guest_next_seq, kTcpAck,
            flow.host_advertised_window(), {}, {});
    } else if ((flags & kTcpFin) != 0u && flow.guest_fin_received) {
        send_tcp_packet(
            dst_ip, src_ip, dst_port, src_port,
            flow.host_seq, flow.guest_next_seq, kTcpAck,
            flow.host_advertised_window(), {}, {});
    }

    if (flow.host_fin_sent &&
        flow.guest_fin_received &&
        !flow.send_win.has_unacked() &&
        flow.tx_pending_remaining() == 0u) {
        if (flow.sock != INVALID_SOCKET) {
            closesocket(flow.sock);
            flow.sock = INVALID_SOCKET;
        }
        flow.closing_time_wait = true;
        flow.time_wait_until = now + std::chrono::seconds(2);
        update_active_socket_count();
    }
}

void QivNetDevice::handle_tx_frame(std::span<const uint8_t> frame) noexcept {
    const uint64_t txc = tx_packets_.fetch_add(1u, std::memory_order_relaxed) + 1u;
    std::atomic_ref<uint64_t>(ctrl_->tx_packets).store(txc, std::memory_order_release);
    host_addrs_.refresh_if_needed(clock_now());

    const EthFrameClass cls = classify_guest_eth_frame(
        frame,
        cfg_.block_host_loopback,
        cfg_.block_private_lan,
        cfg_.gateway_ip,
        cfg_.dns_ip,
        cfg_.test_loopback_alias_ip,
        &host_addrs_);
    if (cls == EthFrameClass::BlockedSsrf) {
        dropped_ssrf_packets_.fetch_add(1u, std::memory_order_relaxed);
        std::atomic_ref<uint64_t>(ctrl_->dropped_packets).fetch_add(1u, std::memory_order_relaxed);
        return;
    }
    if (cls == EthFrameClass::Malformed || cls == EthFrameClass::Unsupported) {
        std::atomic_ref<uint64_t>(ctrl_->dropped_packets).fetch_add(1u, std::memory_order_relaxed);
        return;
    }
    if (cls == EthFrameClass::Arp) {
        handle_arp(frame);
        return;
    }
    const size_t ihl = static_cast<size_t>(frame[14u] & 0x0Fu) * 4u;
    const uint32_t src_ip = rd_be32(frame.data() + 26u);
    const uint32_t dst_ip = rd_be32(frame.data() + 30u);
    if (cls == EthFrameClass::Ipv4Icmp) {
        handle_icmp(frame, src_ip, dst_ip, ihl);
    } else if (cls == EthFrameClass::Ipv4Udp) {
        handle_udp(frame, src_ip, dst_ip, ihl);
    } else if (cls == EthFrameClass::Ipv4Tcp) {
        handle_tcp(frame, src_ip, dst_ip, ihl);
    }
}

QivNetDevice::PollStatus QivNetDevice::poll_nat_sockets() noexcept {
    const auto now = clock_now();
    const uint64_t now_ms = steady_now_ms();
    std::vector<NatKey> to_erase;
    std::array<uint8_t, 1460> recv_buf{};
    PollStatus status{};

    for (auto& [key, flow] : flows_) {
        if (flow.closing_time_wait) {
            if (now >= flow.time_wait_until) {
                to_erase.push_back(key);
            }
            continue;
        }
        const auto idle_limit = (flow.proto == kIpProtoTcp)
            ? ((flow.host_fin_sent && !flow.send_win.has_unacked())
                   ? std::chrono::seconds(5)
                   : std::chrono::seconds(120))
            : std::chrono::seconds(60);
        if ((now - flow.last_active) > idle_limit) {
            to_erase.push_back(key);
            continue;
        }
        if (flow.sock == INVALID_SOCKET) {
            to_erase.push_back(key);
            continue;
        }
        WSANETWORKEVENTS ev{};
        if (WSAEnumNetworkEvents(flow.sock, nullptr, &ev) != 0) {
            continue;
        }
        if (flow.proto == kIpProtoUdp) {
            int bursts_used = 0;
            for (; bursts_used < 16; ++bursts_used) {
                sockaddr_in from{};
                int from_len = sizeof(from);
                const int n = recvfrom(
                    flow.sock,
                    reinterpret_cast<char*>(recv_buf.data()),
                    static_cast<int>(recv_buf.size()),
                    0,
                    reinterpret_cast<sockaddr*>(&from),
                    &from_len);
                if (n <= 0) {
                    break;
                }
                flow.last_active = now;
                const size_t udp_len = 8u + static_cast<size_t>(n);
                const size_t ip_len = 20u + udp_len;
                if (14u + ip_len > QIV_NET_MAX_FRAME) {
                    continue;
                }
                std::vector<uint8_t> eth(14u + ip_len, 0u);
                std::memcpy(eth.data() + 0u, guest_mac_.data(), 6u);
                std::memcpy(eth.data() + 6u, gateway_mac_.data(), 6u);
                wr_be16(eth.data() + 12u, kEtherTypeIpv4);
                eth[14u] = 0x45u;
                wr_be16(eth.data() + 16u, static_cast<uint16_t>(ip_len));
                wr_be16(eth.data() + 18u, ip_id_++);
                eth[22u] = 64u;
                eth[23u] = kIpProtoUdp;
                wr_be32(eth.data() + 26u, flow.dst_ip);
                wr_be32(eth.data() + 30u, flow.guest_ip);
                wr_be16(eth.data() + 24u, inet_checksum_fold(inet_checksum_partial(std::span<const uint8_t>(eth.data() + 14u, 20u))));
                wr_be16(eth.data() + 34u, flow.dst_port);
                wr_be16(eth.data() + 36u, flow.guest_port);
                wr_be16(eth.data() + 38u, static_cast<uint16_t>(udp_len));
                std::memcpy(eth.data() + 42u, recv_buf.data(), static_cast<size_t>(n));
                wr_be16(eth.data() + 40u, transport_checksum(flow.dst_ip, flow.guest_ip, kIpProtoUdp, std::span<const uint8_t>(eth.data() + 34u, udp_len)));
                push_rx_frame(eth);
            }
            if (bursts_used == 16) {
                status.more_data = true;
            }
        } else if (flow.proto == kIpProtoTcp) {
            if ((ev.lNetworkEvents & FD_CLOSE) != 0) {
                flow.sock_remote_closed = true;
            }
            if ((ev.lNetworkEvents & FD_CONNECT) != 0) {
                if (ev.iErrorCode[FD_CONNECT_BIT] != 0) {
                    send_tcp_packet(flow.dst_ip, flow.guest_ip, flow.dst_port, flow.guest_port,
                                    flow.host_seq, flow.guest_next_seq, kTcpRst | kTcpAck, 0u, {}, {});
                    to_erase.push_back(key);
                    continue;
                }
                if (!flow.tcp_connected) {
                    flow.tcp_connected = true;
                    flow.last_active = now;
                    send_syn_ack(flow);
                    flow.host_seq += 1u;
                    flow.send_win.reset(flow.host_seq, flow.peer_wnd);
                }
            }

            // 1. Drain buffered guest-to-host TX payload on FD_WRITE / socket writability.
            bool reset_flow = false;
            if (flow.tcp_connected && flow.tx_pending_remaining() > 0u) {
                const bool was_zero_wnd = (flow.host_advertised_window() == 0u);
                bool drained_any = false;
                while (flow.tx_pending_remaining() > 0u) {
                    const size_t chunk = std::min<size_t>(flow.tx_pending_remaining(), 32768u);
                    const int sent = send(
                        flow.sock,
                        reinterpret_cast<const char*>(flow.tx_pending.data() + flow.tx_pending_offset),
                        static_cast<int>(chunk),
                        0);
                    if (sent > 0) {
                        flow.tx_pending_offset += static_cast<size_t>(sent);
                        drained_any = true;
                        flow.last_active = now;
                    } else if (WSAGetLastError() == WSAEWOULDBLOCK) {
                        break;
                    } else {
                        send_tcp_packet(flow.dst_ip, flow.guest_ip, flow.dst_port, flow.guest_port,
                                        flow.host_seq, flow.guest_next_seq, kTcpRst | kTcpAck, 0u, {}, {});
                        to_erase.push_back(key);
                        reset_flow = true;
                        break;
                    }
                }
                if (reset_flow) {
                    continue;
                }
                if (flow.tx_pending_remaining() == 0u) {
                    flow.tx_pending.clear();
                    flow.tx_pending_offset = 0u;
                    if (flow.pending_shutdown_send) {
                        (void)shutdown(flow.sock, SD_SEND);
                        flow.pending_shutdown_send = false;
                    }
                }
                if (drained_any && (was_zero_wnd || flow.tx_pending_remaining() == 0u)) {
                    send_tcp_packet(
                        flow.dst_ip, flow.guest_ip, flow.dst_port, flow.guest_port,
                        flow.host_seq, flow.guest_next_seq, kTcpAck,
                        flow.host_advertised_window(), {}, {});
                }
            }

            // 2. Receive upstream data strictly paced by guest RCV.WND & TcpSendWindow.
            // Defer recv() until the guest completes the 3-way handshake ACK so a lost SYN|ACK
            // can always be retransmitted cleanly even for server-speaks-first protocols.
            constexpr size_t kMinRxHeadroom = sizeof(QivNetFrameHeader) + 14u + 20u + 20u + 1400u;
            bool drained_socket = false;
            bool closed_cleanly = false;
            if (flow.tcp_connected && flow.guest_handshake_acked && !flow.host_fin_sent) {
                int bursts_used = 0;
                for (; bursts_used < 32; ++bursts_used) {
                    const uint32_t allowed = flow.send_win.can_send_bytes(flow.peer_wnd);
                    if (allowed == 0u) {
                        break;
                    }
                    if (rx_ring_->writable_bytes() < kMinRxHeadroom) {
                        status.rx_backpressured = true;
                        break;
                    }
                    const int to_read = static_cast<int>(
                        std::min<uint32_t>(allowed, static_cast<uint32_t>(flow.peer_mss)));
                    const int n = recv(flow.sock, reinterpret_cast<char*>(recv_buf.data()), to_read, 0);
                    if (n > 0) {
                        flow.last_active = now;
                        std::vector<uint8_t> seg_payload(recv_buf.begin(), recv_buf.begin() + n);
                        send_tcp_packet(
                            flow.dst_ip, flow.guest_ip, flow.dst_port, flow.guest_port,
                            flow.host_seq, flow.guest_next_seq, kTcpPsh | kTcpAck,
                            flow.host_advertised_window(), {}, seg_payload);
                        flow.send_win.record_sent(flow.host_seq, std::move(seg_payload), now_ms, false);
                        flow.host_seq += static_cast<uint32_t>(n);
                    } else if (n == 0) {
                        flow.host_fin_sent = true;
                        send_tcp_packet(
                            flow.dst_ip, flow.guest_ip, flow.dst_port, flow.guest_port,
                            flow.host_seq, flow.guest_next_seq, kTcpFin | kTcpAck,
                            flow.host_advertised_window(), {}, {});
                        flow.send_win.record_sent(flow.host_seq, {}, now_ms, true);
                        flow.host_seq += 1u;
                        closed_cleanly = true;
                        drained_socket = true;
                        break;
                    } else {
                        if (WSAGetLastError() != WSAEWOULDBLOCK) {
                            send_tcp_packet(
                                flow.dst_ip, flow.guest_ip, flow.dst_port, flow.guest_port,
                                flow.host_seq, flow.guest_next_seq, kTcpRst | kTcpAck, 0u, {}, {});
                            to_erase.push_back(key);
                            closed_cleanly = true;
                            reset_flow = true;
                        }
                        drained_socket = true;
                        break;
                    }
                }
                if (reset_flow) {
                    continue;
                }
                if (bursts_used == 32 &&
                    !drained_socket &&
                    flow.send_win.can_send_bytes(flow.peer_wnd) > 0u) {
                    status.more_data = true;
                }
            }
            if (flow.sock_remote_closed && drained_socket && !closed_cleanly && !flow.host_fin_sent) {
                flow.host_fin_sent = true;
                send_tcp_packet(
                    flow.dst_ip, flow.guest_ip, flow.dst_port, flow.guest_port,
                    flow.host_seq, flow.guest_next_seq, kTcpFin | kTcpAck,
                    flow.host_advertised_window(), {}, {});
                flow.send_win.record_sent(flow.host_seq, {}, now_ms, true);
                flow.host_seq += 1u;
            }

            // 3. Poll RTO retransmissions / zero-window persist probes (gated on RX ring headroom
            // so backpressure never burns retry_count_ or silently drops retransmissions).
            if (flow.tcp_connected) {
                if (rx_ring_->writable_bytes() < kMinRxHeadroom) {
                    status.rx_backpressured = true;
                } else {
                    const auto rtx = flow.send_win.poll_retransmit(now_ms);
                    if (rtx.kind == TcpRetransmitAction::Kind::Retransmit && rtx.segment != nullptr) {
                        const uint8_t rtx_flags = rtx.segment->is_fin ? (kTcpFin | kTcpAck) : (kTcpPsh | kTcpAck);
                        send_tcp_packet(
                            flow.dst_ip, flow.guest_ip, flow.dst_port, flow.guest_port,
                            rtx.segment->seq, flow.guest_next_seq, rtx_flags,
                            flow.host_advertised_window(), {}, rtx.segment->payload);
                        tcp_retransmits_.fetch_add(1u, std::memory_order_relaxed);
                    } else if (rtx.kind == TcpRetransmitAction::Kind::ZeroWindowProbe) {
                        const std::array<uint8_t, 1> probe_byte{0x00u};
                        send_tcp_packet(
                            flow.dst_ip, flow.guest_ip, flow.dst_port, flow.guest_port,
                            rtx.probe_seq, flow.guest_next_seq, kTcpAck,
                            flow.host_advertised_window(), {}, probe_byte);
                    } else if (rtx.kind == TcpRetransmitAction::Kind::AbortReset) {
                        send_tcp_packet(
                            flow.dst_ip, flow.guest_ip, flow.dst_port, flow.guest_port,
                            flow.host_seq, flow.guest_next_seq, kTcpRst | kTcpAck, 0u, {}, {});
                        to_erase.push_back(key);
                        continue;
                    }
                }

                if (flow.host_fin_sent &&
                    flow.guest_fin_received &&
                    !flow.send_win.has_unacked() &&
                    flow.tx_pending_remaining() == 0u) {
                    if (flow.sock != INVALID_SOCKET) {
                        closesocket(flow.sock);
                        flow.sock = INVALID_SOCKET;
                    }
                    flow.closing_time_wait = true;
                    flow.time_wait_until = now + std::chrono::seconds(2);
                    continue;
                }

                const uint64_t next_ms = flow.send_win.next_timer_ms(now_ms);
                if (next_ms != ~uint64_t{0u}) {
                    const DWORD clamped = static_cast<DWORD>(std::clamp<uint64_t>(next_ms, 10u, 250u));
                    status.next_timer_ms = std::min<DWORD>(status.next_timer_ms, clamped);
                }
            }
        }
    }

    for (const auto& k : to_erase) {
        if (auto it = flows_.find(k); it != flows_.end()) {
            if (it->second.sock != INVALID_SOCKET) {
                closesocket(it->second.sock);
            }
            flows_.erase(it);
        }
    }
    update_active_socket_count();
    return status;
}

void QivNetDevice::worker_loop() noexcept {
    std::array<uint8_t, QIV_NET_MAX_FRAME> frame_buf{};

    while (!stop_flag_.load(std::memory_order_acquire)) {
        bool did_work = false;
        for (int burst = 0; burst < 64; ++burst) {
            const uint32_t avail = tx_ring_->readable_bytes();
            if (avail < sizeof(QivNetFrameHeader)) {
                break;
            }
            QivNetFrameHeader hdr{};
            if (tx_ring_->peek(std::as_writable_bytes(std::span<QivNetFrameHeader>(&hdr, 1u))) != sizeof(hdr)) {
                break;
            }
            if (hdr.frame_len == 0u || hdr.frame_len > QIV_NET_MAX_FRAME) {
                tx_ring_->discard_all();
                std::atomic_ref<uint64_t>(ctrl_->dropped_packets).fetch_add(1u, std::memory_order_relaxed);
                break;
            }
            if (avail < sizeof(QivNetFrameHeader) + hdr.frame_len) {
                // Wait for full frame payload to become visible before consuming header.
                break;
            }
            (void)tx_ring_->pop(std::as_writable_bytes(std::span<QivNetFrameHeader>(&hdr, 1u)));
            const size_t got = tx_ring_->pop(
                std::as_writable_bytes(std::span<uint8_t>(frame_buf.data(), hdr.frame_len)));
            if (got == hdr.frame_len) {
                handle_tx_frame(std::span<const uint8_t>(frame_buf.data(), got));
                did_work = true;
            }
        }

        PollStatus poll{};
        if (!flows_.empty()) {
            WSAResetEvent(net_event_);
            poll = poll_nat_sockets();
            if (poll.more_data) {
                did_work = true;
            }
        }

        if (did_work) {
            continue;
        }

        // Dekker sleep at 0.0% idle host CPU waiting on stop, guest doorbell, or Winsock event.
        tx_ring_->set_host_sleeping(true);
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if (tx_ring_->readable_bytes() >= sizeof(QivNetFrameHeader)) {
            tx_ring_->set_host_sleeping(false);
            continue;
        }
        HANDLE waits[3] = {stop_event_, bus_alloc_.doorbell_event, net_event_};
        DWORD timeout_ms = INFINITE;
        if (poll.rx_backpressured) {
            timeout_ms = 2u;
        } else if (poll.next_timer_ms != INFINITE) {
            timeout_ms = poll.next_timer_ms;
        } else if (!flows_.empty()) {
            timeout_ms = 5000u;
        }
        const DWORD wr = WaitForMultipleObjects(3u, waits, FALSE, timeout_ms);
        tx_ring_->set_host_sleeping(false);
        if (wr == WAIT_OBJECT_0) {
            break;
        }
    }

    close_all_flows();
}

} // namespace qiv::devices

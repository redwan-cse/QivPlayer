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

} // namespace

bool is_blocked_egress_ipv4(uint32_t ipv4_host_order, bool block_host_loopback) noexcept {
    const uint8_t a = static_cast<uint8_t>((ipv4_host_order >> 24) & 0xFFu);
    const uint8_t b = static_cast<uint8_t>((ipv4_host_order >> 16) & 0xFFu);
    if (a == 0u) { return true; }                        // 0.0.0.0/8
    if (block_host_loopback && a == 127u) { return true; } // 127.0.0.0/8 host loopback SSRF
    if (a == 169u && b == 254u) { return true; }         // 169.254.0.0/16 link-local/metadata
    if (a >= 224u) { return true; }                      // Multicast + reserved
    return false;
}

EthFrameClass classify_guest_eth_frame(
    std::span<const uint8_t> eth_frame,
    bool block_host_loopback) noexcept {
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
    if (is_blocked_egress_ipv4(dst_ip, block_host_loopback)) {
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
    const QivNetConfig& cfg) {
    auto bus_res = bus.register_device(
        QIV_DEV_NET,
        QIV_NET_RING_TOTAL_SIZE,
        QIV_NET_AUX_SIZE,
        0ULL);
    if (!bus_res.has_value()) {
        return std::unexpected(bus_res.error());
    }

    auto dev = std::unique_ptr<QivNetDevice>(new QivNetDevice());
    dev->bus_ = &bus;
    dev->bus_alloc_ = *bus_res;
    dev->cfg_ = cfg;
    dev->guest_mac_ = cfg.guest_mac;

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
    if (is_blocked_egress_ipv4(real_dst_ip, cfg_.block_host_loopback)) {
        dropped_ssrf_packets_.fetch_add(1u, std::memory_order_relaxed);
        return;
    }

    const NatKey key{kIpProtoUdp, src_port, dst_ip, dst_port};
    auto it = flows_.find(key);
    if (it == flows_.end()) {
        if (flows_.size() >= cfg_.max_nat_sockets) {
            return;
        }
        SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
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
        flow.last_active = std::chrono::steady_clock::now();
        it = flows_.emplace(key, flow).first;
        active_sockets_.store(flows_.size(), std::memory_order_release);
    }

    it->second.last_active = std::chrono::steady_clock::now();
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

void QivNetDevice::send_tcp_packet(
    uint32_t src_ip,
    uint32_t dst_ip,
    uint16_t src_port,
    uint16_t dst_port,
    uint32_t seq,
    uint32_t ack,
    uint8_t flags,
    std::span<const uint8_t> payload) noexcept {
    const size_t tcp_len = 20u + payload.size();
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
    tcp[12u] = 0x50u; // 20-byte header
    tcp[13u] = flags;
    wr_be16(tcp + 14u, 32768u);
    if (!payload.empty()) {
        std::memcpy(tcp + 20u, payload.data(), payload.size());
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
    const uint8_t flags = tcp[13u];
    const size_t payload_len = (14u + static_cast<size_t>(total_len)) - (tcp_off + data_off);
    const auto payload = frame.subspan(tcp_off + data_off, payload_len);

    // Reject Android opportunistic Private DNS (DoT port 853) on our virtual DNS proxy immediately
    // with TCP RST|ACK so DnsResolver falls back to plain DNS (port 53) without waiting on timeouts.
    if (dst_ip == cfg_.dns_ip && dst_port == 853u) {
        if ((flags & kTcpSyn) != 0u) {
            send_tcp_packet(dst_ip, src_ip, dst_port, src_port, 0u, seq + 1u, kTcpRst | kTcpAck, {});
        }
        return;
    }

    const bool is_dns_proxy = (dst_ip == cfg_.dns_ip && dst_port == 53u);
    if (!is_dns_proxy && (dst_ip == cfg_.gateway_ip || dst_ip == cfg_.dns_ip)) {
        dropped_ssrf_packets_.fetch_add(1u, std::memory_order_relaxed);
        return;
    }
    const uint32_t real_dst_ip = is_dns_proxy ? cfg_.upstream_dns : dst_ip;
    if (is_blocked_egress_ipv4(real_dst_ip, cfg_.block_host_loopback)) {
        dropped_ssrf_packets_.fetch_add(1u, std::memory_order_relaxed);
        return;
    }

    const NatKey key{kIpProtoTcp, src_port, dst_ip, dst_port};
    if ((flags & kTcpRst) != 0u) {
        if (auto it = flows_.find(key); it != flows_.end()) {
            closesocket(it->second.sock);
            flows_.erase(it);
            active_sockets_.store(flows_.size(), std::memory_order_release);
        }
        return;
    }

    auto it = flows_.find(key);
    if ((flags & kTcpSyn) != 0u && (flags & kTcpAck) == 0u) {
        if (it != flows_.end()) {
            if (!it->second.tcp_connected && seq + 1u == it->second.guest_next_seq) {
                it->second.last_active = std::chrono::steady_clock::now();
                return; // Benign SYN retransmit while non-blocking connect() is still in progress
            }
            if (it->second.tcp_connected && seq + 1u == it->second.guest_next_seq) {
                send_tcp_packet(dst_ip, src_ip, dst_port, src_port,
                                it->second.host_seq - 1u, it->second.guest_next_seq, kTcpSyn | kTcpAck, {});
                return;
            }
            closesocket(it->second.sock);
            flows_.erase(it);
        }
        if (flows_.size() >= cfg_.max_nat_sockets) {
            send_tcp_packet(dst_ip, src_ip, dst_port, src_port, 0u, seq + 1u, kTcpRst | kTcpAck, {});
            return;
        }
        SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (s == INVALID_SOCKET) {
            send_tcp_packet(dst_ip, src_ip, dst_port, src_port, 0u, seq + 1u, kTcpRst | kTcpAck, {});
            return;
        }
        u_long nb = 1u;
        (void)ioctlsocket(s, FIONBIO, &nb);
        (void)WSAEventSelect(s, net_event_, FD_CONNECT | FD_READ | FD_CLOSE);

        sockaddr_in dst_addr{};
        dst_addr.sin_family = AF_INET;
        dst_addr.sin_addr.s_addr = htonl(real_dst_ip);
        dst_addr.sin_port = htons(dst_port);
        const int rc = connect(s, reinterpret_cast<const sockaddr*>(&dst_addr), sizeof(dst_addr));
        if (rc == SOCKET_ERROR && WSAGetLastError() != WSAEWOULDBLOCK) {
            closesocket(s);
            send_tcp_packet(dst_ip, src_ip, dst_port, src_port, 0u, seq + 1u, kTcpRst | kTcpAck, {});
            return;
        }

        NatFlow flow{};
        flow.sock = s;
        flow.guest_ip = src_ip;
        flow.guest_port = src_port;
        flow.dst_ip = dst_ip;
        flow.dst_port = dst_port;
        flow.proto = kIpProtoTcp;
        flow.tcp_connected = (rc == 0);
        flow.host_seq = next_tcp_seq_;
        next_tcp_seq_ += 65536u;
        flow.guest_next_seq = seq + 1u;
        flow.last_active = std::chrono::steady_clock::now();
        if (flow.tcp_connected) {
            send_tcp_packet(dst_ip, src_ip, dst_port, src_port, flow.host_seq, flow.guest_next_seq, kTcpSyn | kTcpAck, {});
            flow.host_seq += 1u;
        }
        flows_.emplace(key, flow);
        active_sockets_.store(flows_.size(), std::memory_order_release);
        return;
    }

    if (it == flows_.end()) {
        return;
    }
    auto& flow = it->second;
    flow.last_active = std::chrono::steady_clock::now();
    if (!payload.empty() && flow.tcp_connected && !flow.guest_fin_received) {
        if (seq == flow.guest_next_seq) {
            const int sent = send(flow.sock, reinterpret_cast<const char*>(payload.data()), static_cast<int>(payload.size()), 0);
            if (sent > 0) {
                flow.guest_next_seq += static_cast<uint32_t>(sent);
                send_tcp_packet(dst_ip, src_ip, dst_port, src_port, flow.host_seq, flow.guest_next_seq, kTcpAck, {});
            }
        } else {
            // Re-ACK expected sequence number on guest retransmit/out-of-order segment without duplicating data.
            send_tcp_packet(dst_ip, src_ip, dst_port, src_port, flow.host_seq, flow.guest_next_seq, kTcpAck, {});
        }
    }
    if ((flags & kTcpFin) != 0u && !flow.guest_fin_received &&
        seq + static_cast<uint32_t>(payload.size()) == flow.guest_next_seq) {
        flow.guest_next_seq += 1u;
        flow.guest_fin_received = true;
        (void)shutdown(flow.sock, SD_SEND);
        if (flow.host_fin_sent) {
            send_tcp_packet(dst_ip, src_ip, dst_port, src_port, flow.host_seq, flow.guest_next_seq, kTcpAck, {});
            closesocket(flow.sock);
            flows_.erase(it);
            active_sockets_.store(flows_.size(), std::memory_order_release);
        } else {
            send_tcp_packet(dst_ip, src_ip, dst_port, src_port, flow.host_seq, flow.guest_next_seq, kTcpAck, {});
        }
    }
}

void QivNetDevice::handle_tx_frame(std::span<const uint8_t> frame) noexcept {
    const uint64_t txc = tx_packets_.fetch_add(1u, std::memory_order_relaxed) + 1u;
    std::atomic_ref<uint64_t>(ctrl_->tx_packets).store(txc, std::memory_order_release);

    const EthFrameClass cls = classify_guest_eth_frame(frame, cfg_.block_host_loopback);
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
    const auto now = std::chrono::steady_clock::now();
    std::vector<NatKey> to_erase;
    std::array<uint8_t, 1460> recv_buf{};
    PollStatus status{};

    for (auto& [key, flow] : flows_) {
        const auto idle_limit = flow.host_fin_sent ? std::chrono::seconds(5) : std::chrono::seconds(60);
        if ((now - flow.last_active) > idle_limit) {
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
            if ((ev.lNetworkEvents & FD_CONNECT) != 0) {
                if (ev.iErrorCode[FD_CONNECT_BIT] != 0) {
                    send_tcp_packet(flow.dst_ip, flow.guest_ip, flow.dst_port, flow.guest_port,
                                    flow.host_seq, flow.guest_next_seq, kTcpRst | kTcpAck, {});
                    to_erase.push_back(key);
                    continue;
                }
                if (!flow.tcp_connected) {
                    flow.tcp_connected = true;
                    send_tcp_packet(flow.dst_ip, flow.guest_ip, flow.dst_port, flow.guest_port,
                                    flow.host_seq, flow.guest_next_seq, kTcpSyn | kTcpAck, {});
                    flow.host_seq += 1u;
                }
            }
            bool drained_socket = false;
            bool closed_cleanly = false;
            if (flow.tcp_connected && !flow.host_fin_sent) {
                constexpr size_t kMinRxHeadroom = sizeof(QivNetFrameHeader) + 14u + 20u + 20u + 1400u;
                int bursts_used = 0;
                for (; bursts_used < 16; ++bursts_used) {
                    if (rx_ring_->writable_bytes() < kMinRxHeadroom) {
                        status.rx_backpressured = true;
                        break;
                    }
                    const int n = recv(flow.sock, reinterpret_cast<char*>(recv_buf.data()), 1400, 0);
                    if (n > 0) {
                        flow.last_active = now;
                        send_tcp_packet(
                            flow.dst_ip, flow.guest_ip, flow.dst_port, flow.guest_port,
                            flow.host_seq, flow.guest_next_seq, kTcpPsh | kTcpAck,
                            std::span<const uint8_t>(recv_buf.data(), static_cast<size_t>(n)));
                        flow.host_seq += static_cast<uint32_t>(n);
                    } else if (n == 0) {
                        flow.host_fin_sent = true;
                        send_tcp_packet(flow.dst_ip, flow.guest_ip, flow.dst_port, flow.guest_port,
                                        flow.host_seq, flow.guest_next_seq, kTcpFin | kTcpAck, {});
                        flow.host_seq += 1u;
                        if (flow.guest_fin_received) {
                            to_erase.push_back(key);
                        }
                        closed_cleanly = true;
                        drained_socket = true;
                        break;
                    } else {
                        if (WSAGetLastError() != WSAEWOULDBLOCK) {
                            send_tcp_packet(flow.dst_ip, flow.guest_ip, flow.dst_port, flow.guest_port,
                                            flow.host_seq, flow.guest_next_seq, kTcpRst | kTcpAck, {});
                            to_erase.push_back(key);
                            closed_cleanly = true;
                        }
                        drained_socket = true;
                        break;
                    }
                }
                if (bursts_used == 16 && !drained_socket) {
                    status.more_data = true;
                }
            }
            if ((ev.lNetworkEvents & FD_CLOSE) != 0 && drained_socket && !closed_cleanly && !flow.host_fin_sent) {
                flow.host_fin_sent = true;
                send_tcp_packet(flow.dst_ip, flow.guest_ip, flow.dst_port, flow.guest_port,
                                flow.host_seq, flow.guest_next_seq, kTcpFin | kTcpAck, {});
                flow.host_seq += 1u;
                if (flow.guest_fin_received) {
                    to_erase.push_back(key);
                }
            }
        }
    }

    for (const auto& k : to_erase) {
        if (auto it = flows_.find(k); it != flows_.end()) {
            closesocket(it->second.sock);
            flows_.erase(it);
        }
    }
    active_sockets_.store(flows_.size(), std::memory_order_release);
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
        const DWORD timeout_ms = poll.rx_backpressured ? 2u : (flows_.empty() ? INFINITE : 5000u);
        const DWORD wr = WaitForMultipleObjects(3u, waits, FALSE, timeout_ms);
        tx_ring_->set_host_sleeping(false);
        if (wr == WAIT_OBJECT_0) {
            break;
        }
    }

    close_all_flows();
}

} // namespace qiv::devices

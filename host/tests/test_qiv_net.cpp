// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "devices/host_address_set.hpp"
#include "devices/qiv_adb.hpp"
#include "devices/qiv_net.hpp"
#include "devices/qiv_net_ipv6.hpp"
#include "vmm/qiv_bus.hpp"

#include <catch2/catch_test_macros.hpp>

#include <charconv>
#include <chrono>
#include <cstdint>
#include <string_view>
#include <vector>

namespace {

uint32_t parse_ipv4(std::string_view s) {
    uint32_t ip = 0u;
    size_t pos = 0u;
    for (int part = 0; part < 4; ++part) {
        const size_t dot = (part < 3) ? s.find('.', pos) : s.size();
        REQUIRE(dot != std::string_view::npos);
        uint32_t octet = 0u;
        const auto [ptr, ec] = std::from_chars(s.data() + pos, s.data() + dot, octet);
        REQUIRE(ec == std::errc{});
        REQUIRE(ptr == s.data() + dot);
        REQUIRE(octet <= 255u);
        ip = (ip << 8) | octet;
        pos = dot + 1u;
    }
    return ip;
}

} // namespace

TEST_CASE("NAT egress policy is a table, and the host's own address is in it", "[devices][net][f12]") {
    qiv::devices::HostAddressSet host;
    host.set_for_test({parse_ipv4("203.0.113.7")});
    const qiv::devices::QivNetConfig cfg{}; // defaults: block_host_loopback=true, block_private_lan=true

    struct Case {
        const char* ip;
        bool blocked;
    };
    const Case cases[] = {
        {"0.0.0.0", true},          // this-network (0.0.0.0/8)
        {"0.255.255.255", true},    // this-network upper bound
        {"127.0.0.1", true},        // loopback (127.0.0.0/8)
        {"127.255.255.254", true},  // loopback upper bound
        {"169.254.169.254", true},  // link-local / cloud metadata (169.254.0.0/16)
        {"10.1.2.3", true},         // RFC 1918 (10.0.0.0/8)
        {"172.16.0.1", true},       // RFC 1918 (172.16.0.0/12)
        {"172.31.255.254", true},   // RFC 1918 upper bound
        {"192.168.1.1", true},      // RFC 1918 (192.168.0.0/16)
        {"100.64.0.1", true},       // CGNAT (100.64.0.0/10)
        {"100.127.255.254", true},  // CGNAT upper bound
        {"224.0.0.251", true},      // multicast (224.0.0.0/4)
        {"240.0.0.1", true},        // reserved (240.0.0.0/4)
        {"255.255.255.255", true},  // limited broadcast
        {"203.0.113.7", true},      // the host itself
        {"203.0.113.8", false},     // adjacent public address
        {"1.1.1.1", false},         // public resolver
        {"172.15.255.255", false},  // just below 172.16/12
        {"172.32.0.1", false},      // just above 172.16/12
        {"100.63.255.255", false},  // just below 100.64/10
        {"100.128.0.1", false},     // just above 100.64/10
    };
    for (const Case& c : cases) {
        CAPTURE(c.ip);
        REQUIRE(qiv::devices::is_blocked_egress_ipv4(cfg, host, parse_ipv4(c.ip)) == c.blocked);
    }

    // With block_private_lan=false, private ranges are allowed, while link-local/multicast/host IP stay blocked.
    qiv::devices::QivNetConfig lan_open{};
    lan_open.block_private_lan = false;
    REQUIRE_FALSE(qiv::devices::is_blocked_egress_ipv4(lan_open, host, parse_ipv4("192.168.1.1")));
    REQUIRE_FALSE(qiv::devices::is_blocked_egress_ipv4(lan_open, host, parse_ipv4("10.1.2.3")));
    REQUIRE_FALSE(qiv::devices::is_blocked_egress_ipv4(lan_open, host, parse_ipv4("100.64.0.1")));
    REQUIRE(qiv::devices::is_blocked_egress_ipv4(lan_open, host, parse_ipv4("169.254.169.254")));
    REQUIRE(qiv::devices::is_blocked_egress_ipv4(lan_open, host, parse_ipv4("203.0.113.7")));
    REQUIRE(qiv::devices::is_blocked_egress_ipv4(lan_open, host, parse_ipv4("127.0.0.1")));
}

TEST_CASE("HostAddressSet refreshes from Windows and retains previous list on failure", "[devices][net][f12]") {
    qiv::devices::HostAddressSet live;
    REQUIRE(live.refresh());
    REQUIRE_FALSE(live.snapshot().empty());

    qiv::devices::HostAddressSet fake;
    bool fail_next = false;
    fake.set_enumerator_for_test([&](std::string& err) -> std::optional<std::vector<uint32_t>> {
        if (fail_next) {
            err = "simulated GetAdaptersAddresses error";
            return std::nullopt;
        }
        return std::vector<uint32_t>{parse_ipv4("203.0.113.10"), parse_ipv4("198.51.100.20")};
    });
    REQUIRE(fake.refresh());
    REQUIRE(fake.contains(parse_ipv4("203.0.113.10")));
    REQUIRE(fake.contains(parse_ipv4("198.51.100.20")));
    REQUIRE_FALSE(fake.contains(parse_ipv4("203.0.113.11")));

    // Later refresh failure keeps previous list intact and records diagnostic.
    fail_next = true;
    REQUIRE_FALSE(fake.refresh());
    REQUIRE(fake.contains(parse_ipv4("203.0.113.10")));
    REQUIRE(fake.contains(parse_ipv4("198.51.100.20")));
    REQUIRE(fake.last_error().find("simulated") != std::string::npos);

    // 30-second fallback interval refreshes automatically when elapsed.
    int calls = 0;
    fake.set_enumerator_for_test([&](std::string&) -> std::optional<std::vector<uint32_t>> {
        ++calls;
        return std::vector<uint32_t>{parse_ipv4("203.0.113.55")};
    });
    const auto now = std::chrono::steady_clock::now();
    fake.refresh_if_needed(now + std::chrono::seconds(5));
    REQUIRE(calls == 0);
    fake.refresh_if_needed(now + std::chrono::seconds(31));
    REQUIRE(calls == 1);
    REQUIRE(fake.contains(parse_ipv4("203.0.113.55")));
}

TEST_CASE("NAT classifier blocks host interface IP while keeping virtual gateway and DNS working",
          "[devices][net][f12]") {
    auto build_udp = [](uint32_t src_ip, uint32_t dst_ip, uint16_t src_port, uint16_t dst_port) {
        std::vector<uint8_t> f(14u + 20u + 8u + 4u, 0u);
        f[12] = 0x08u;
        f[13] = 0x00u;
        f[14] = 0x45u;
        const uint16_t total_len = 20u + 8u + 4u;
        f[16] = static_cast<uint8_t>(total_len >> 8);
        f[17] = static_cast<uint8_t>(total_len & 0xFFu);
        f[22] = 64u;
        f[23] = 17u; // UDP
        f[26] = static_cast<uint8_t>((src_ip >> 24) & 0xFFu);
        f[27] = static_cast<uint8_t>((src_ip >> 16) & 0xFFu);
        f[28] = static_cast<uint8_t>((src_ip >> 8) & 0xFFu);
        f[29] = static_cast<uint8_t>(src_ip & 0xFFu);
        f[30] = static_cast<uint8_t>((dst_ip >> 24) & 0xFFu);
        f[31] = static_cast<uint8_t>((dst_ip >> 16) & 0xFFu);
        f[32] = static_cast<uint8_t>((dst_ip >> 8) & 0xFFu);
        f[33] = static_cast<uint8_t>(dst_ip & 0xFFu);
        f[34] = static_cast<uint8_t>(src_port >> 8);
        f[35] = static_cast<uint8_t>(src_port & 0xFFu);
        f[36] = static_cast<uint8_t>(dst_port >> 8);
        f[37] = static_cast<uint8_t>(dst_port & 0xFFu);
        f[39] = 12u;
        return f;
    };

    qiv::devices::HostAddressSet host;
    host.set_for_test({parse_ipv4("203.0.113.7")});

    qiv::devices::QivNetConfig cls_cfg{};
    const auto to_host = build_udp(parse_ipv4("10.0.2.15"), parse_ipv4("203.0.113.7"), 40000u, 8080u);
    REQUIRE(qiv::devices::classify_guest_eth_frame(to_host, cls_cfg, &host) ==
            qiv::devices::EthFrameClass::BlockedSsrf);

    const auto to_peer = build_udp(parse_ipv4("10.0.2.15"), parse_ipv4("203.0.113.8"), 40000u, 8080u);
    REQUIRE(qiv::devices::classify_guest_eth_frame(to_peer, cls_cfg, &host) ==
            qiv::devices::EthFrameClass::Ipv4Udp);

    // Virtual DNS & gateway remain non-egress even when host addresses are checked.
    const auto to_vdns = build_udp(parse_ipv4("10.0.2.15"), parse_ipv4("10.0.2.3"), 40001u, 53u);
    REQUIRE(qiv::devices::classify_guest_eth_frame(to_vdns, cls_cfg, &host) ==
            qiv::devices::EthFrameClass::Ipv4Udp);

    // Startup fails closed when host address list cannot be enumerated.
    qiv::vmm::QivBus dummy_bus;
    auto create_res = qiv::devices::QivNetDevice::create(
        dummy_bus,
        qiv::devices::QivNetConfig{},
        [](std::string& err) -> std::optional<std::vector<uint32_t>> {
            err = "simulated startup enumeration error";
            return std::nullopt;
        });
    REQUIRE_FALSE(create_res.has_value());
    REQUIRE(create_res.error().find("simulated startup enumeration error") != std::string::npos);
}

TEST_CASE("NAT full flow table evicts least valuable flow instead of refusing new TCP connection",
          "[devices][net][f12][s42]") {
    WSADATA wsa{};
    REQUIRE(WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
    struct WsaGuard {
        ~WsaGuard() { WSACleanup(); }
    } wsa_guard;

    // Bind a local TCP listener on 127.0.0.1:0 so zero packets leave loopback.
    SOCKET listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    REQUIRE(listener != INVALID_SOCKET);
    struct SockGuard {
        SOCKET s = INVALID_SOCKET;
        ~SockGuard() {
            if (s != INVALID_SOCKET) {
                closesocket(s);
            }
        }
    } listen_guard{listener};

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0u;
    REQUIRE(bind(listener, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0);
    REQUIRE(listen(listener, 128) == 0);
    int addr_len = sizeof(addr);
    REQUIRE(getsockname(listener, reinterpret_cast<sockaddr*>(&addr), &addr_len) == 0);
    const uint16_t listen_port = ntohs(addr.sin_port);

    struct alignas(64) Aligned64 {
        uint8_t b[64];
    };
    std::vector<Aligned64> ring_blocks((QIV_NET_RING_TOTAL_SIZE + 63u) / 64u);
    std::vector<Aligned64> aux_blocks((QIV_NET_AUX_SIZE + 63u) / 64u);
    std::span<uint8_t> ring_mem(reinterpret_cast<uint8_t*>(ring_blocks.data()), QIV_NET_RING_TOTAL_SIZE);
    std::span<uint8_t> aux_mem(reinterpret_cast<uint8_t*>(aux_blocks.data()), QIV_NET_AUX_SIZE);
    qiv::devices::QivNetConfig cfg{};
    cfg.block_host_loopback = false;
    cfg.max_nat_sockets = 8u;

    auto now = std::chrono::steady_clock::now();
    auto dev_res = qiv::devices::QivNetDevice::create_for_test(
        ring_mem,
        aux_mem,
        cfg,
        [](std::string&) -> std::optional<std::vector<uint32_t>> {
            return std::vector<uint32_t>{parse_ipv4("203.0.113.7")};
        },
        [&]() { return now; });
    REQUIRE(dev_res.has_value());
    auto& dev = *dev_res;

    auto build_tcp_syn = [](uint32_t src_ip, uint32_t dst_ip, uint16_t src_port, uint16_t dst_port, uint32_t seq) {
        std::vector<uint8_t> f(14u + 20u + 20u, 0u);
        f[12] = 0x08u;
        f[13] = 0x00u;
        f[14] = 0x45u;
        f[16] = 0u;
        f[17] = 40u;
        f[22] = 64u;
        f[23] = 6u; // TCP
        f[26] = static_cast<uint8_t>((src_ip >> 24) & 0xFFu);
        f[27] = static_cast<uint8_t>((src_ip >> 16) & 0xFFu);
        f[28] = static_cast<uint8_t>((src_ip >> 8) & 0xFFu);
        f[29] = static_cast<uint8_t>(src_ip & 0xFFu);
        f[30] = static_cast<uint8_t>((dst_ip >> 24) & 0xFFu);
        f[31] = static_cast<uint8_t>((dst_ip >> 16) & 0xFFu);
        f[32] = static_cast<uint8_t>((dst_ip >> 8) & 0xFFu);
        f[33] = static_cast<uint8_t>(dst_ip & 0xFFu);
        f[34] = static_cast<uint8_t>(src_port >> 8);
        f[35] = static_cast<uint8_t>(src_port & 0xFFu);
        f[36] = static_cast<uint8_t>(dst_port >> 8);
        f[37] = static_cast<uint8_t>(dst_port & 0xFFu);
        f[38] = static_cast<uint8_t>((seq >> 24) & 0xFFu);
        f[39] = static_cast<uint8_t>((seq >> 16) & 0xFFu);
        f[40] = static_cast<uint8_t>((seq >> 8) & 0xFFu);
        f[41] = static_cast<uint8_t>(seq & 0xFFu);
        f[46] = 0x50u; // data_off = 20
        f[47] = 0x02u; // SYN
        f[48] = 0xFFu;
        f[49] = 0xFFu;
        return f;
    };

    // Fill all 8 slots from source port range 20000..20007.
    for (uint16_t p = 0u; p < 8u; ++p) {
        now += std::chrono::milliseconds(10);
        dev->process_tx_frame_for_test(
            build_tcp_syn(parse_ipv4("10.0.2.15"), parse_ipv4("127.0.0.1"), static_cast<uint16_t>(20000u + p), listen_port, 1000u + p));
    }
    REQUIRE(dev->active_sockets() == 8u);
    while (dev->pop_rx_frame_for_test().has_value()) {
    }

    // Open a 9th flow from a different source port (30001): MUST evict oldest victim (20000) with RST,
    // NOT RST the newcomer (30001).
    now += std::chrono::milliseconds(10);
    dev->process_tx_frame_for_test(
        build_tcp_syn(parse_ipv4("10.0.2.15"), parse_ipv4("127.0.0.1"), 30001u, listen_port, 9000u));

    bool saw_rst_for_victim = false;
    bool saw_rst_for_newcomer = false;
    while (auto rx = dev->pop_rx_frame_for_test()) {
        if (rx->size() >= 54u && (*rx)[23] == 6u) {
            const uint16_t dst_port = static_cast<uint16_t>((static_cast<uint16_t>((*rx)[36]) << 8) | (*rx)[37]);
            const uint8_t tcp_flags = (*rx)[47];
            if ((tcp_flags & 0x04u) != 0u) {
                if (dst_port == 20000u) {
                    saw_rst_for_victim = true;
                }
                if (dst_port == 30001u) {
                    saw_rst_for_newcomer = true;
                }
            }
        }
    }
    REQUIRE(saw_rst_for_victim);
    REQUIRE_FALSE(saw_rst_for_newcomer);
    REQUIRE(dev->evicted_flows() == 1u);
    REQUIRE(dev->active_sockets() == 8u);
}

TEST_CASE("NAT victim class order, token bucket, and 1000-flow admission under eviction",
          "[devices][net][f12][s42]") {
    using qiv::devices::NatFlowClass;
    using qiv::devices::NatFlowPolicyView;
    using qiv::devices::NatTokenBucket;

    const auto t0 = std::chrono::steady_clock::now();
    // 1. Victim priority order: Closed < IdleUdp < EmbryonicTcp < ActiveUdp < EstablishedTcp, LRU inside class.
    const std::vector<NatFlowPolicyView> all_classes{
        // [0] Established TCP (oldest timestamp, must still lose to every lower class)
        {.proto = 6u, .sock_valid = true, .tcp_connected = true, .guest_handshake_acked = true, .closing = false,
         .last_active = t0 - std::chrono::seconds(100)},
        // [1] Active UDP (last_active 5s ago)
        {.proto = 17u, .sock_valid = true, .last_active = t0 - std::chrono::seconds(5)},
        // [2] Embryonic TCP (never finished handshake)
        {.proto = 6u, .sock_valid = true, .tcp_connected = false, .guest_handshake_acked = false, .closing = false,
         .last_active = t0 - std::chrono::seconds(2)},
        // [3] Idle UDP (35s idle >= 30s)
        {.proto = 17u, .sock_valid = true, .last_active = t0 - std::chrono::seconds(35)},
        // [4] Closing TCP (newest timestamp, still evicted first because Closed)
        {.proto = 6u, .sock_valid = true, .tcp_connected = true, .guest_handshake_acked = true, .closing = true,
         .last_active = t0},
    };
    REQUIRE(qiv::devices::classify_nat_flow(all_classes[4], t0) == NatFlowClass::Closed);
    REQUIRE(qiv::devices::classify_nat_flow(all_classes[3], t0) == NatFlowClass::IdleUdp);
    REQUIRE(qiv::devices::classify_nat_flow(all_classes[2], t0) == NatFlowClass::EmbryonicTcp);
    REQUIRE(qiv::devices::classify_nat_flow(all_classes[1], t0) == NatFlowClass::ActiveUdp);
    REQUIRE(qiv::devices::classify_nat_flow(all_classes[0], t0) == NatFlowClass::EstablishedTcp);

    REQUIRE(qiv::devices::pick_nat_victim(std::span<const NatFlowPolicyView>(all_classes), t0) == 4u);
    REQUIRE(qiv::devices::pick_nat_victim(std::span<const NatFlowPolicyView>(all_classes).subspan(0u, 4u), t0) == 3u);
    REQUIRE(qiv::devices::pick_nat_victim(std::span<const NatFlowPolicyView>(all_classes).subspan(0u, 3u), t0) == 2u);
    REQUIRE(qiv::devices::pick_nat_victim(std::span<const NatFlowPolicyView>(all_classes).subspan(0u, 2u), t0) == 1u);

    // LRU tie-break within the same class.
    const std::vector<NatFlowPolicyView> same_class{
        {.proto = 17u, .sock_valid = true, .last_active = t0 - std::chrono::seconds(4)},
        {.proto = 17u, .sock_valid = true, .last_active = t0 - std::chrono::seconds(20)},
        {.proto = 17u, .sock_valid = true, .last_active = t0 - std::chrono::seconds(10)},
    };
    REQUIRE(qiv::devices::pick_nat_victim(same_class, t0) == 1u);

    // 2. Token bucket: TCP 64/s burst 256 refuses 257th inside same second and recovers as clock advances.
    NatTokenBucket tcp_bucket(64u, 256u);
    for (uint32_t i = 0u; i < 256u; ++i) {
        REQUIRE(tcp_bucket.take(t0));
    }
    REQUIRE_FALSE(tcp_bucket.take(t0));
    REQUIRE_FALSE(tcp_bucket.take(t0 + std::chrono::milliseconds(15))); // 15 * 64 = 960 < 1000
    REQUIRE(tcp_bucket.take(t0 + std::chrono::milliseconds(16)));       // 16 * 64 = 1024 >= 1000
    REQUIRE_FALSE(tcp_bucket.take(t0 + std::chrono::milliseconds(16)));

    NatTokenBucket udp_bucket(256u, 512u);
    for (uint32_t i = 0u; i < 512u; ++i) {
        REQUIRE(udp_bucket.take(t0));
    }
    REQUIRE_FALSE(udp_bucket.take(t0));
    REQUIRE(udp_bucket.take(t0 + std::chrono::milliseconds(4))); // 4 * 256 = 1024 >= 1000

    // 3. Live QivNetDevice: 1000 UDP flows from one port range on default max_nat_sockets=512
    //    do not block a subsequent flow from another source port, and TCP rate budget drops 257th SYN.
    WSADATA wsa{};
    REQUIRE(WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
    struct WsaGuard {
        ~WsaGuard() { WSACleanup(); }
    } wsa_guard;

    SOCKET udp_sink = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    REQUIRE(udp_sink != INVALID_SOCKET);
    SOCKET tcp_sink = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    REQUIRE(tcp_sink != INVALID_SOCKET);
    struct MultiSockGuard {
        SOCKET a = INVALID_SOCKET;
        SOCKET b = INVALID_SOCKET;
        ~MultiSockGuard() {
            if (a != INVALID_SOCKET) { closesocket(a); }
            if (b != INVALID_SOCKET) { closesocket(b); }
        }
    } sock_guard{udp_sink, tcp_sink};

    sockaddr_in udp_addr{};
    udp_addr.sin_family = AF_INET;
    udp_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    udp_addr.sin_port = 0u;
    REQUIRE(bind(udp_sink, reinterpret_cast<const sockaddr*>(&udp_addr), sizeof(udp_addr)) == 0);
    int udp_len = sizeof(udp_addr);
    REQUIRE(getsockname(udp_sink, reinterpret_cast<sockaddr*>(&udp_addr), &udp_len) == 0);
    const uint16_t udp_port = ntohs(udp_addr.sin_port);
    u_long nb = 1u;
    REQUIRE(ioctlsocket(udp_sink, FIONBIO, &nb) == 0);

    sockaddr_in tcp_addr{};
    tcp_addr.sin_family = AF_INET;
    tcp_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    tcp_addr.sin_port = 0u;
    REQUIRE(bind(tcp_sink, reinterpret_cast<const sockaddr*>(&tcp_addr), sizeof(tcp_addr)) == 0);
    REQUIRE(listen(tcp_sink, 128) == 0);
    int tcp_len = sizeof(tcp_addr);
    REQUIRE(getsockname(tcp_sink, reinterpret_cast<sockaddr*>(&tcp_addr), &tcp_len) == 0);
    const uint16_t tcp_port = ntohs(tcp_addr.sin_port);

    struct alignas(64) Aligned64 {
        uint8_t b[64];
    };
    std::vector<Aligned64> ring_blocks((QIV_NET_RING_TOTAL_SIZE + 63u) / 64u);
    std::vector<Aligned64> aux_blocks((QIV_NET_AUX_SIZE + 63u) / 64u);
    std::span<uint8_t> ring_mem(reinterpret_cast<uint8_t*>(ring_blocks.data()), QIV_NET_RING_TOTAL_SIZE);
    std::span<uint8_t> aux_mem(reinterpret_cast<uint8_t*>(aux_blocks.data()), QIV_NET_AUX_SIZE);

    qiv::devices::QivNetConfig cfg{};
    cfg.block_host_loopback = false; // localhost-only unit test; default max_nat_sockets=512
    auto now = t0;
    auto dev_res = qiv::devices::QivNetDevice::create_for_test(
        ring_mem,
        aux_mem,
        cfg,
        [](std::string&) -> std::optional<std::vector<uint32_t>> {
            return std::vector<uint32_t>{parse_ipv4("203.0.113.7")};
        },
        [&]() { return now; });
    REQUIRE(dev_res.has_value());
    auto& dev = *dev_res;

    auto build_udp_payload = [](uint32_t src_ip, uint32_t dst_ip, uint16_t src_port, uint16_t dst_port, std::string_view msg) {
        const size_t udp_bytes = 8u + msg.size();
        const size_t ip_bytes = 20u + udp_bytes;
        std::vector<uint8_t> f(14u + ip_bytes, 0u);
        f[12] = 0x08u;
        f[13] = 0x00u;
        f[14] = 0x45u;
        f[16] = static_cast<uint8_t>(ip_bytes >> 8);
        f[17] = static_cast<uint8_t>(ip_bytes & 0xFFu);
        f[22] = 64u;
        f[23] = 17u;
        f[26] = static_cast<uint8_t>((src_ip >> 24) & 0xFFu);
        f[27] = static_cast<uint8_t>((src_ip >> 16) & 0xFFu);
        f[28] = static_cast<uint8_t>((src_ip >> 8) & 0xFFu);
        f[29] = static_cast<uint8_t>(src_ip & 0xFFu);
        f[30] = static_cast<uint8_t>((dst_ip >> 24) & 0xFFu);
        f[31] = static_cast<uint8_t>((dst_ip >> 16) & 0xFFu);
        f[32] = static_cast<uint8_t>((dst_ip >> 8) & 0xFFu);
        f[33] = static_cast<uint8_t>(dst_ip & 0xFFu);
        f[34] = static_cast<uint8_t>(src_port >> 8);
        f[35] = static_cast<uint8_t>(src_port & 0xFFu);
        f[36] = static_cast<uint8_t>(dst_port >> 8);
        f[37] = static_cast<uint8_t>(dst_port & 0xFFu);
        f[38] = static_cast<uint8_t>(udp_bytes >> 8);
        f[39] = static_cast<uint8_t>(udp_bytes & 0xFFu);
        std::memcpy(f.data() + 42u, msg.data(), msg.size());
        return f;
    };

    // Open 1000 UDP flows from source ports 10000..10999 (10 ms apart -> 100/s < 256/s budget).
    for (uint16_t i = 0u; i < 1000u; ++i) {
        now += std::chrono::milliseconds(10);
        dev->process_tx_frame_for_test(
            build_udp_payload(parse_ipv4("10.0.2.15"), parse_ipv4("127.0.0.1"), static_cast<uint16_t>(10000u + i), udp_port, "FLOOD"));
    }
    REQUIRE(dev->active_sockets() == 512u);
    REQUIRE(dev->evicted_flows() == 488u);
    REQUIRE(dev->budget_dropped_flows() == 0u);

    // Drain any queued flood packets from udp_sink.
    char drain_buf[64]{};
    while (recv(udp_sink, drain_buf, sizeof(drain_buf), 0) > 0) {
    }

    // Now open a flow from a second source port (40001): MUST be admitted via eviction and deliver payload.
    now += std::chrono::milliseconds(10);
    dev->process_tx_frame_for_test(
        build_udp_payload(parse_ipv4("10.0.2.15"), parse_ipv4("127.0.0.1"), 40001u, udp_port, "SECOND_APP_OK"));
    REQUIRE(dev->active_sockets() == 512u);
    REQUIRE(dev->evicted_flows() == 489u);

    bool got_second_app = false;
    for (int attempt = 0; attempt < 50 && !got_second_app; ++attempt) {
        const int n = recv(udp_sink, drain_buf, sizeof(drain_buf), 0);
        if (n > 0 && std::string_view(drain_buf, static_cast<size_t>(n)) == "SECOND_APP_OK") {
            got_second_app = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    REQUIRE(got_second_app);

    // 4. Live TCP token-bucket test: 256 SYNs at identical timestamp succeed, 257th is dropped,
    //    and advancing the injected clock by 20 ms admits the 258th.
    auto build_tcp_syn = [](uint32_t src_ip, uint32_t dst_ip, uint16_t src_port, uint16_t dst_port, uint32_t seq) {
        std::vector<uint8_t> f(14u + 20u + 20u, 0u);
        f[12] = 0x08u;
        f[13] = 0x00u;
        f[14] = 0x45u;
        f[17] = 40u;
        f[22] = 64u;
        f[23] = 6u;
        f[26] = static_cast<uint8_t>((src_ip >> 24) & 0xFFu);
        f[27] = static_cast<uint8_t>((src_ip >> 16) & 0xFFu);
        f[28] = static_cast<uint8_t>((src_ip >> 8) & 0xFFu);
        f[29] = static_cast<uint8_t>(src_ip & 0xFFu);
        f[30] = static_cast<uint8_t>((dst_ip >> 24) & 0xFFu);
        f[31] = static_cast<uint8_t>((dst_ip >> 16) & 0xFFu);
        f[32] = static_cast<uint8_t>((dst_ip >> 8) & 0xFFu);
        f[33] = static_cast<uint8_t>(dst_ip & 0xFFu);
        f[34] = static_cast<uint8_t>(src_port >> 8);
        f[35] = static_cast<uint8_t>(src_port & 0xFFu);
        f[36] = static_cast<uint8_t>(dst_port >> 8);
        f[37] = static_cast<uint8_t>(dst_port & 0xFFu);
        f[38] = static_cast<uint8_t>((seq >> 24) & 0xFFu);
        f[39] = static_cast<uint8_t>((seq >> 16) & 0xFFu);
        f[40] = static_cast<uint8_t>((seq >> 8) & 0xFFu);
        f[41] = static_cast<uint8_t>(seq & 0xFFu);
        f[46] = 0x50u;
        f[47] = 0x02u;
        f[48] = 0xFFu;
        f[49] = 0xFFu;
        return f;
    };

    const auto burst_t = now;
    for (uint16_t i = 0u; i < 256u; ++i) {
        dev->process_tx_frame_for_test(
            build_tcp_syn(parse_ipv4("10.0.2.15"), parse_ipv4("127.0.0.1"), static_cast<uint16_t>(50000u + i), tcp_port, 100u + i));
    }
    REQUIRE(dev->budget_dropped_flows() == 0u);
    const uint64_t evicted_before_drop = dev->evicted_flows();

    // 257th SYN at the exact same timestamp hits the empty token bucket and is dropped without evicting.
    dev->process_tx_frame_for_test(
        build_tcp_syn(parse_ipv4("10.0.2.15"), parse_ipv4("127.0.0.1"), 51000u, tcp_port, 999u));
    REQUIRE(dev->budget_dropped_flows() == 1u);
    REQUIRE(dev->evicted_flows() == evicted_before_drop);

    // Advancing injected clock refills >= 1 token (20 ms * 64/s = 1280 milli-tokens) and admits the next SYN.
    now = burst_t + std::chrono::milliseconds(20);
    dev->process_tx_frame_for_test(
        build_tcp_syn(parse_ipv4("10.0.2.15"), parse_ipv4("127.0.0.1"), 51001u, tcp_port, 1000u));
    REQUIRE(dev->budget_dropped_flows() == 1u);
    REQUIRE(dev->evicted_flows() == evicted_before_drop + 1u);
}

TEST_CASE("Connected UDP drops stray datagrams from non-peer sender", "[devices][net][f12][s43]") {
    WSADATA wsa{};
    REQUIRE(WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
    struct WsaGuard {
        ~WsaGuard() { WSACleanup(); }
    } wsa_guard;

    SOCKET peer_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    SOCKET attacker_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    REQUIRE(peer_sock != INVALID_SOCKET);
    REQUIRE(attacker_sock != INVALID_SOCKET);
    struct PairGuard {
        SOCKET a = INVALID_SOCKET;
        SOCKET b = INVALID_SOCKET;
        ~PairGuard() {
            if (a != INVALID_SOCKET) { closesocket(a); }
            if (b != INVALID_SOCKET) { closesocket(b); }
        }
    } guard{peer_sock, attacker_sock};

    sockaddr_in peer_addr{};
    peer_addr.sin_family = AF_INET;
    peer_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    peer_addr.sin_port = 0u;
    REQUIRE(bind(peer_sock, reinterpret_cast<const sockaddr*>(&peer_addr), sizeof(peer_addr)) == 0);
    int peer_len = sizeof(peer_addr);
    REQUIRE(getsockname(peer_sock, reinterpret_cast<sockaddr*>(&peer_addr), &peer_len) == 0);
    const uint16_t peer_port = ntohs(peer_addr.sin_port);

    sockaddr_in atk_addr{};
    atk_addr.sin_family = AF_INET;
    atk_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    atk_addr.sin_port = 0u;
    REQUIRE(bind(attacker_sock, reinterpret_cast<const sockaddr*>(&atk_addr), sizeof(atk_addr)) == 0);

    struct alignas(64) Aligned64 {
        uint8_t b[64];
    };
    std::vector<Aligned64> ring_blocks((QIV_NET_RING_TOTAL_SIZE + 63u) / 64u);
    std::vector<Aligned64> aux_blocks((QIV_NET_AUX_SIZE + 63u) / 64u);
    std::span<uint8_t> ring_mem(reinterpret_cast<uint8_t*>(ring_blocks.data()), QIV_NET_RING_TOTAL_SIZE);
    std::span<uint8_t> aux_mem(reinterpret_cast<uint8_t*>(aux_blocks.data()), QIV_NET_AUX_SIZE);

    qiv::devices::QivNetConfig cfg{};
    cfg.block_host_loopback = false;
    auto dev_res = qiv::devices::QivNetDevice::create_for_test(
        ring_mem,
        aux_mem,
        cfg,
        [](std::string&) -> std::optional<std::vector<uint32_t>> {
            return std::vector<uint32_t>{parse_ipv4("203.0.113.7")};
        });
    REQUIRE(dev_res.has_value());
    auto& dev = *dev_res;

    const std::string_view req = "HELLO_PEER";
    const size_t udp_bytes = 8u + req.size();
    const size_t ip_bytes = 20u + udp_bytes;
    std::vector<uint8_t> f(14u + ip_bytes, 0u);
    f[12] = 0x08u;
    f[13] = 0x00u;
    f[14] = 0x45u;
    f[16] = static_cast<uint8_t>(ip_bytes >> 8);
    f[17] = static_cast<uint8_t>(ip_bytes & 0xFFu);
    f[22] = 64u;
    f[23] = 17u;
    const uint32_t src_ip = parse_ipv4("10.0.2.15");
    const uint32_t dst_ip = parse_ipv4("127.0.0.1");
    f[26] = static_cast<uint8_t>((src_ip >> 24) & 0xFFu);
    f[27] = static_cast<uint8_t>((src_ip >> 16) & 0xFFu);
    f[28] = static_cast<uint8_t>((src_ip >> 8) & 0xFFu);
    f[29] = static_cast<uint8_t>(src_ip & 0xFFu);
    f[30] = static_cast<uint8_t>((dst_ip >> 24) & 0xFFu);
    f[31] = static_cast<uint8_t>((dst_ip >> 16) & 0xFFu);
    f[32] = static_cast<uint8_t>((dst_ip >> 8) & 0xFFu);
    f[33] = static_cast<uint8_t>(dst_ip & 0xFFu);
    f[34] = static_cast<uint8_t>(41234u >> 8);
    f[35] = static_cast<uint8_t>(41234u & 0xFFu);
    f[36] = static_cast<uint8_t>(peer_port >> 8);
    f[37] = static_cast<uint8_t>(peer_port & 0xFFu);
    f[38] = static_cast<uint8_t>(udp_bytes >> 8);
    f[39] = static_cast<uint8_t>(udp_bytes & 0xFFu);
    std::memcpy(f.data() + 42u, req.data(), req.size());

    dev->process_tx_frame_for_test(f);

    // Receive from peer_sock to learn the NAT flow's ephemeral host endpoint.
    char recv_buf[128]{};
    sockaddr_in nat_ep{};
    int nat_ep_len = sizeof(nat_ep);
    const int n = recvfrom(peer_sock, recv_buf, sizeof(recv_buf), 0,
                           reinterpret_cast<sockaddr*>(&nat_ep), &nat_ep_len);
    REQUIRE(n == static_cast<int>(req.size()));

    // Send a forged datagram from attacker_sock (NOT peer_sock) to the NAT socket's local port.
    const std::string_view forged = "FORGED_INJECTION";
    REQUIRE(sendto(attacker_sock, forged.data(), static_cast<int>(forged.size()), 0,
                   reinterpret_cast<const sockaddr*>(&nat_ep), nat_ep_len) == static_cast<int>(forged.size()));

    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    dev->poll_nat_for_test();
    bool received_forged = false;
    while (auto rx = dev->pop_rx_frame_for_test()) {
        if (rx->size() >= 42u + forged.size()) {
            const std::string_view payload(reinterpret_cast<const char*>(rx->data() + 42u), rx->size() - 42u);
            if (payload == forged) {
                received_forged = true;
            }
        }
    }
    REQUIRE_FALSE(received_forged);

    // Legitimate reply from peer_sock MUST still arrive at the guest.
    const std::string_view legit = "LEGIT_PEER_REPLY";
    REQUIRE(sendto(peer_sock, legit.data(), static_cast<int>(legit.size()), 0,
                   reinterpret_cast<const sockaddr*>(&nat_ep), nat_ep_len) == static_cast<int>(legit.size()));
    bool received_legit = false;
    for (int attempt = 0; attempt < 25 && !received_legit; ++attempt) {
        dev->poll_nat_for_test();
        while (auto rx = dev->pop_rx_frame_for_test()) {
            if (rx->size() >= 42u + legit.size()) {
                const std::string_view payload(reinterpret_cast<const char*>(rx->data() + 42u), rx->size() - 42u);
                if (payload == legit) {
                    received_legit = true;
                }
            }
        }
        if (!received_legit) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }
    REQUIRE(received_legit);
}

TEST_CASE("DNS forwarder randomizes upstream txid and rejects mismatched sender, id, or question",
          "[devices][net][f12][s43]") {
    auto build_dns_packet = [](uint16_t txid, bool is_response, std::initializer_list<std::string_view> labels,
                               uint16_t qtype = 1u, uint16_t qclass = 1u) {
        std::vector<uint8_t> pkt(12u, 0u);
        pkt[0] = static_cast<uint8_t>(txid >> 8);
        pkt[1] = static_cast<uint8_t>(txid & 0xFFu);
        pkt[2] = is_response ? 0x81u : 0x01u;
        pkt[3] = is_response ? 0x80u : 0x00u;
        pkt[5] = 1u; // QDCOUNT = 1
        for (const auto lbl : labels) {
            pkt.push_back(static_cast<uint8_t>(lbl.size()));
            pkt.insert(pkt.end(), lbl.begin(), lbl.end());
        }
        pkt.push_back(0u);
        pkt.push_back(static_cast<uint8_t>(qtype >> 8));
        pkt.push_back(static_cast<uint8_t>(qtype & 0xFFu));
        pkt.push_back(static_cast<uint8_t>(qclass >> 8));
        pkt.push_back(static_cast<uint8_t>(qclass & 0xFFu));
        return pkt;
    };

    // 1. Pure unit tests on dns_question_hash and dns_reply_matches.
    const auto q_lower = build_dns_packet(0x1122u, false, {"example", "com"});
    const auto q_upper = build_dns_packet(0x3344u, true, {"EXAMPLE", "COM"});
    const auto q_other = build_dns_packet(0x3344u, true, {"evil", "com"});
    const auto q_aaaa = build_dns_packet(0x3344u, true, {"example", "com"}, 28u, 1u);

    const auto h_lower = qiv::devices::dns_question_hash(q_lower);
    const auto h_upper = qiv::devices::dns_question_hash(q_upper);
    const auto h_other = qiv::devices::dns_question_hash(q_other);
    const auto h_aaaa = qiv::devices::dns_question_hash(q_aaaa);
    REQUIRE(h_lower.has_value());
    REQUIRE(h_upper.has_value());
    REQUIRE(h_other.has_value());
    REQUIRE(h_aaaa.has_value());
    REQUIRE(*h_lower == *h_upper); // Case-insensitive QNAME match
    REQUIRE(*h_lower != *h_other);
    REQUIRE(*h_lower != *h_aaaa);

    // Compression pointer loop in QNAME must be rejected cleanly.
    std::vector<uint8_t> loop_pkt(18u, 0u);
    loop_pkt[5] = 1u;
    loop_pkt[12] = 0xC0u;
    loop_pkt[13] = 12u; // self-loop pointer
    REQUIRE_FALSE(qiv::devices::dns_question_hash(loop_pkt).has_value());

    qiv::devices::PendingDnsQuery pq{};
    pq.guest_txid = 0x1122u;
    pq.upstream_txid = 0x3344u;
    pq.resolver_ip = parse_ipv4("1.1.1.1");
    pq.resolver_port = 53u;
    pq.question_hash = *h_lower;

    REQUIRE(qiv::devices::dns_reply_matches(pq, parse_ipv4("1.1.1.1"), 53u, q_upper));
    REQUIRE_FALSE(qiv::devices::dns_reply_matches(pq, parse_ipv4("8.8.8.8"), 53u, q_upper)); // wrong sender IP
    REQUIRE_FALSE(qiv::devices::dns_reply_matches(pq, parse_ipv4("1.1.1.1"), 5353u, q_upper)); // wrong sender port
    REQUIRE_FALSE(qiv::devices::dns_reply_matches(pq, parse_ipv4("1.1.1.1"), 53u, q_other)); // wrong question
    REQUIRE_FALSE(qiv::devices::dns_reply_matches(pq, parse_ipv4("1.1.1.1"), 53u, q_aaaa)); // wrong QTYPE
    auto wrong_id = q_upper;
    wrong_id[1] ^= 0x01u;
    REQUIRE_FALSE(qiv::devices::dns_reply_matches(pq, parse_ipv4("1.1.1.1"), 53u, wrong_id)); // wrong txid
    auto query_bit = q_upper;
    query_bit[2] &= 0x7Fu; // QR=0
    REQUIRE_FALSE(qiv::devices::dns_reply_matches(pq, parse_ipv4("1.1.1.1"), 53u, query_bit));

    // 2. Live QivNetDevice DNS forwarder test against a localhost fake resolver.
    WSADATA wsa{};
    REQUIRE(WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
    struct WsaGuard {
        ~WsaGuard() { WSACleanup(); }
    } wsa_guard;

    SOCKET fake_dns = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    SOCKET rogue_dns = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    REQUIRE(fake_dns != INVALID_SOCKET);
    REQUIRE(rogue_dns != INVALID_SOCKET);
    struct PairGuard {
        SOCKET a = INVALID_SOCKET;
        SOCKET b = INVALID_SOCKET;
        ~PairGuard() {
            if (a != INVALID_SOCKET) { closesocket(a); }
            if (b != INVALID_SOCKET) { closesocket(b); }
        }
    } guard{fake_dns, rogue_dns};

    sockaddr_in dns_addr{};
    dns_addr.sin_family = AF_INET;
    dns_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    dns_addr.sin_port = 0u;
    REQUIRE(bind(fake_dns, reinterpret_cast<const sockaddr*>(&dns_addr), sizeof(dns_addr)) == 0);
    int dns_len = sizeof(dns_addr);
    REQUIRE(getsockname(fake_dns, reinterpret_cast<sockaddr*>(&dns_addr), &dns_len) == 0);
    const uint16_t fake_dns_port = ntohs(dns_addr.sin_port);

    sockaddr_in rogue_addr{};
    rogue_addr.sin_family = AF_INET;
    rogue_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    rogue_addr.sin_port = 0u;
    REQUIRE(bind(rogue_dns, reinterpret_cast<const sockaddr*>(&rogue_addr), sizeof(rogue_addr)) == 0);

    struct alignas(64) Aligned64 {
        uint8_t b[64];
    };
    std::vector<Aligned64> ring_blocks((QIV_NET_RING_TOTAL_SIZE + 63u) / 64u);
    std::vector<Aligned64> aux_blocks((QIV_NET_AUX_SIZE + 63u) / 64u);
    std::span<uint8_t> ring_mem(reinterpret_cast<uint8_t*>(ring_blocks.data()), QIV_NET_RING_TOTAL_SIZE);
    std::span<uint8_t> aux_mem(reinterpret_cast<uint8_t*>(aux_blocks.data()), QIV_NET_AUX_SIZE);

    qiv::devices::QivNetConfig cfg{};
    cfg.block_host_loopback = false;
    cfg.use_host_resolvers = false;
    cfg.fallback_dns = parse_ipv4("127.0.0.1");
    cfg.upstream_dns_port = fake_dns_port;

    auto now = std::chrono::steady_clock::now();
    auto dev_res = qiv::devices::QivNetDevice::create_for_test(
        ring_mem,
        aux_mem,
        cfg,
        [](std::string&) -> std::optional<std::vector<uint32_t>> {
            return std::vector<uint32_t>{parse_ipv4("203.0.113.7")};
        },
        [&]() { return now; });
    REQUIRE(dev_res.has_value());
    auto& dev = *dev_res;

    auto wrap_guest_dns_frame = [&](uint16_t guest_port, std::span<const uint8_t> dns_payload) {
        const size_t udp_bytes = 8u + dns_payload.size();
        const size_t ip_bytes = 20u + udp_bytes;
        std::vector<uint8_t> f(14u + ip_bytes, 0u);
        f[12] = 0x08u; f[13] = 0x00u; f[14] = 0x45u;
        f[16] = static_cast<uint8_t>(ip_bytes >> 8);
        f[17] = static_cast<uint8_t>(ip_bytes & 0xFFu);
        f[22] = 64u; f[23] = 17u;
        const uint32_t src_ip = parse_ipv4("10.0.2.15");
        const uint32_t dst_ip = cfg.dns_ip;
        f[26] = static_cast<uint8_t>((src_ip >> 24) & 0xFFu);
        f[27] = static_cast<uint8_t>((src_ip >> 16) & 0xFFu);
        f[28] = static_cast<uint8_t>((src_ip >> 8) & 0xFFu);
        f[29] = static_cast<uint8_t>(src_ip & 0xFFu);
        f[30] = static_cast<uint8_t>((dst_ip >> 24) & 0xFFu);
        f[31] = static_cast<uint8_t>((dst_ip >> 16) & 0xFFu);
        f[32] = static_cast<uint8_t>((dst_ip >> 8) & 0xFFu);
        f[33] = static_cast<uint8_t>(dst_ip & 0xFFu);
        f[34] = static_cast<uint8_t>(guest_port >> 8);
        f[35] = static_cast<uint8_t>(guest_port & 0xFFu);
        f[36] = 0u; f[37] = 53u;
        f[38] = static_cast<uint8_t>(udp_bytes >> 8);
        f[39] = static_cast<uint8_t>(udp_bytes & 0xFFu);
        std::memcpy(f.data() + 42u, dns_payload.data(), dns_payload.size());
        return f;
    };

    const uint16_t guest_txid = 0xABCDu;
    const auto query = build_dns_packet(guest_txid, false, {"example", "com"});
    dev->process_tx_frame_for_test(wrap_guest_dns_frame(42001u, query));
    REQUIRE(dev->pending_dns_queries() == 1u);

    uint8_t req_buf[256]{};
    sockaddr_in nat_ep{};
    int nat_ep_len = sizeof(nat_ep);
    const int rlen = recvfrom(fake_dns, reinterpret_cast<char*>(req_buf), sizeof(req_buf), 0,
                              reinterpret_cast<sockaddr*>(&nat_ep), &nat_ep_len);
    REQUIRE(rlen == static_cast<int>(query.size()));
    const uint16_t upstream_txid = static_cast<uint16_t>((static_cast<uint16_t>(req_buf[0]) << 8) | req_buf[1]);

    // (a) Spoofed reply from rogue socket (different port): dropped by connected socket.
    const auto rogue_reply = build_dns_packet(upstream_txid, true, {"example", "com"});
    REQUIRE(sendto(rogue_dns, reinterpret_cast<const char*>(rogue_reply.data()),
                   static_cast<int>(rogue_reply.size()), 0,
                   reinterpret_cast<const sockaddr*>(&nat_ep), nat_ep_len) == static_cast<int>(rogue_reply.size()));

    // (b) Wrong txid from real resolver socket: rejected and counted.
    const auto bad_txid_reply = build_dns_packet(static_cast<uint16_t>(upstream_txid ^ 0x00FFu), true, {"example", "com"});
    REQUIRE(sendto(fake_dns, reinterpret_cast<const char*>(bad_txid_reply.data()),
                   static_cast<int>(bad_txid_reply.size()), 0,
                   reinterpret_cast<const sockaddr*>(&nat_ep), nat_ep_len) == static_cast<int>(bad_txid_reply.size()));

    // (c) Right txid from real resolver, but different question: rejected and counted.
    const auto bad_q_reply = build_dns_packet(upstream_txid, true, {"wrong", "example"});
    REQUIRE(sendto(fake_dns, reinterpret_cast<const char*>(bad_q_reply.data()),
                   static_cast<int>(bad_q_reply.size()), 0,
                   reinterpret_cast<const sockaddr*>(&nat_ep), nat_ep_len) == static_cast<int>(bad_q_reply.size()));

    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    dev->poll_nat_for_test();
    REQUIRE_FALSE(dev->pop_rx_frame_for_test().has_value());
    REQUIRE(dev->dropped_dns_replies() >= 2u);
    REQUIRE(dev->pending_dns_queries() == 1u);

    // (d) Valid reply with matching upstream_txid + question (case-folded): delivered with guest_txid restored!
    const auto good_reply = build_dns_packet(upstream_txid, true, {"EXAMPLE", "COM"});
    REQUIRE(sendto(fake_dns, reinterpret_cast<const char*>(good_reply.data()),
                   static_cast<int>(good_reply.size()), 0,
                   reinterpret_cast<const sockaddr*>(&nat_ep), nat_ep_len) == static_cast<int>(good_reply.size()));

    std::optional<std::vector<uint8_t>> delivered;
    for (int attempt = 0; attempt < 25 && !delivered.has_value(); ++attempt) {
        dev->poll_nat_for_test();
        delivered = dev->pop_rx_frame_for_test();
        if (!delivered.has_value()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }
    REQUIRE(delivered.has_value());
    REQUIRE(delivered->size() >= 42u + good_reply.size());
    const uint16_t rx_txid = static_cast<uint16_t>((static_cast<uint16_t>((*delivered)[42]) << 8) | (*delivered)[43]);
    REQUIRE(rx_txid == guest_txid);
    REQUIRE(dev->pending_dns_queries() == 0u);

    // 3. Open DNS queries expire cleanly after kDnsQueryTimeout (5 s).
    dev->process_tx_frame_for_test(wrap_guest_dns_frame(42002u, query));
    REQUIRE(dev->pending_dns_queries() == 1u);
    now += std::chrono::seconds(6);
    dev->poll_nat_for_test();
    REQUIRE(dev->pending_dns_queries() == 0u);
}

TEST_CASE("DNS forwarder uses host resolver when fallback is unreachable while blocking guest egress to private resolver",
          "[devices][net][f12][s44]") {
    WSADATA wsa{};
    REQUIRE(WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
    struct WsaGuard {
        ~WsaGuard() { WSACleanup(); }
    } wsa_guard;

    SOCKET host_dns = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    REQUIRE(host_dns != INVALID_SOCKET);
    struct SockGuard {
        SOCKET s = INVALID_SOCKET;
        ~SockGuard() {
            if (s != INVALID_SOCKET) { closesocket(s); }
        }
    } guard{host_dns};

    sockaddr_in dns_addr{};
    dns_addr.sin_family = AF_INET;
    dns_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    dns_addr.sin_port = 0u;
    REQUIRE(bind(host_dns, reinterpret_cast<const sockaddr*>(&dns_addr), sizeof(dns_addr)) == 0);
    int dns_len = sizeof(dns_addr);
    REQUIRE(getsockname(host_dns, reinterpret_cast<sockaddr*>(&dns_addr), &dns_len) == 0);
    const uint16_t host_dns_port = ntohs(dns_addr.sin_port);
    u_long nb = 1u;
    REQUIRE(ioctlsocket(host_dns, FIONBIO, &nb) == 0);

    struct alignas(64) Aligned64 {
        uint8_t b[64];
    };
    std::vector<Aligned64> ring_blocks((QIV_NET_RING_TOTAL_SIZE + 63u) / 64u);
    std::vector<Aligned64> aux_blocks((QIV_NET_AUX_SIZE + 63u) / 64u);
    std::span<uint8_t> ring_mem(reinterpret_cast<uint8_t*>(ring_blocks.data()), QIV_NET_RING_TOTAL_SIZE);
    std::span<uint8_t> aux_mem(reinterpret_cast<uint8_t*>(aux_blocks.data()), QIV_NET_AUX_SIZE);

    qiv::devices::QivNetConfig cfg{}; // defaults: block_host_loopback=true, block_private_lan=true, use_host_resolvers=true
    cfg.fallback_dns = parse_ipv4("198.51.100.254"); // unreachable fallback
    cfg.upstream_dns_port = host_dns_port;

    auto now = std::chrono::steady_clock::now();
    auto dev_res = qiv::devices::QivNetDevice::create_for_test(
        ring_mem,
        aux_mem,
        cfg,
        [](std::string&) -> std::optional<std::vector<uint32_t>> {
            return std::vector<uint32_t>{parse_ipv4("203.0.113.7")};
        },
        [&]() { return now; });
    REQUIRE(dev_res.has_value());
    auto& dev = *dev_res;
    // Host resolver is on loopback/private address: allowed for the DNS forwarder, blocked for direct guest egress!
    dev->set_host_resolvers_for_test({parse_ipv4("127.0.0.1")});

    std::vector<uint8_t> query(12u, 0u);
    query[0] = 0x55u;
    query[1] = 0x66u;
    query[2] = 0x01u;
    query[5] = 1u;
    const std::string_view q1 = "corp";
    const std::string_view q2 = "internal";
    query.push_back(static_cast<uint8_t>(q1.size()));
    query.insert(query.end(), q1.begin(), q1.end());
    query.push_back(static_cast<uint8_t>(q2.size()));
    query.insert(query.end(), q2.begin(), q2.end());
    query.push_back(0u);
    query.push_back(0u); query.push_back(1u);
    query.push_back(0u); query.push_back(1u);

    const size_t udp_bytes = 8u + query.size();
    const size_t ip_bytes = 20u + udp_bytes;
    std::vector<uint8_t> f(14u + ip_bytes, 0u);
    f[12] = 0x08u; f[13] = 0x00u; f[14] = 0x45u;
    f[16] = static_cast<uint8_t>(ip_bytes >> 8);
    f[17] = static_cast<uint8_t>(ip_bytes & 0xFFu);
    f[22] = 64u; f[23] = 17u;
    const uint32_t src_ip = parse_ipv4("10.0.2.15");
    const uint32_t dst_ip = cfg.dns_ip;
    f[26] = static_cast<uint8_t>((src_ip >> 24) & 0xFFu);
    f[27] = static_cast<uint8_t>((src_ip >> 16) & 0xFFu);
    f[28] = static_cast<uint8_t>((src_ip >> 8) & 0xFFu);
    f[29] = static_cast<uint8_t>(src_ip & 0xFFu);
    f[30] = static_cast<uint8_t>((dst_ip >> 24) & 0xFFu);
    f[31] = static_cast<uint8_t>((dst_ip >> 16) & 0xFFu);
    f[32] = static_cast<uint8_t>((dst_ip >> 8) & 0xFFu);
    f[33] = static_cast<uint8_t>(dst_ip & 0xFFu);
    f[34] = static_cast<uint8_t>(43001u >> 8);
    f[35] = static_cast<uint8_t>(43001u & 0xFFu);
    f[36] = 0u; f[37] = 53u;
    f[38] = static_cast<uint8_t>(udp_bytes >> 8);
    f[39] = static_cast<uint8_t>(udp_bytes & 0xFFu);
    std::memcpy(f.data() + 42u, query.data(), query.size());

    dev->process_tx_frame_for_test(f);

    uint8_t req_buf[256]{};
    sockaddr_in nat_ep{};
    int nat_ep_len = sizeof(nat_ep);
    int rlen = -1;
    for (int i = 0; i < 20; ++i) {
        rlen = recvfrom(host_dns, reinterpret_cast<char*>(req_buf), sizeof(req_buf), 0,
                        reinterpret_cast<sockaddr*>(&nat_ep), &nat_ep_len);
        if (rlen > 0) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    REQUIRE(rlen == static_cast<int>(query.size()));
    std::vector<uint8_t> reply(req_buf, req_buf + rlen);
    reply[2] |= 0x80u;
    REQUIRE(sendto(host_dns, reinterpret_cast<const char*>(reply.data()), static_cast<int>(reply.size()), 0,
                   reinterpret_cast<const sockaddr*>(&nat_ep), nat_ep_len) == static_cast<int>(reply.size()));

    std::optional<std::vector<uint8_t>> delivered;
    for (int attempt = 0; attempt < 25 && !delivered.has_value(); ++attempt) {
        dev->poll_nat_for_test();
        delivered = dev->pop_rx_frame_for_test();
        if (!delivered.has_value()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }
    REQUIRE(delivered.has_value());
    REQUIRE((*delivered)[42] == 0x55u);
    REQUIRE((*delivered)[43] == 0x66u);

    // Direct guest egress to that same loopback/private resolver IP stays strictly blocked!
    const uint64_t ssrf_before = dev->dropped_ssrf_packets();
    std::vector<uint8_t> direct_egress = f;
    const uint32_t loopback_ip = parse_ipv4("127.0.0.1");
    direct_egress[30] = static_cast<uint8_t>((loopback_ip >> 24) & 0xFFu);
    direct_egress[31] = static_cast<uint8_t>((loopback_ip >> 16) & 0xFFu);
    direct_egress[32] = static_cast<uint8_t>((loopback_ip >> 8) & 0xFFu);
    direct_egress[33] = static_cast<uint8_t>(loopback_ip & 0xFFu);
    dev->process_tx_frame_for_test(direct_egress);
    REQUIRE(dev->dropped_ssrf_packets() == ssrf_before + 1u);

    // Multi-resolver failover: unresponsive primary host resolver fails over to second resolver
    // after kDnsAttemptTimeout (1500 ms) on the injected clock.
    dev->set_host_resolvers_for_test({parse_ipv4("198.51.100.253"), parse_ipv4("127.0.0.1")});
    f[34] = static_cast<uint8_t>(43002u >> 8);
    f[35] = static_cast<uint8_t>(43002u & 0xFFu);
    dev->process_tx_frame_for_test(f);
    REQUIRE(dev->pending_dns_queries() == 1u);
    REQUIRE(recvfrom(host_dns, reinterpret_cast<char*>(req_buf), sizeof(req_buf), 0,
                     reinterpret_cast<sockaddr*>(&nat_ep), &nat_ep_len) < 0);

    // Advance injected clock past 1500 ms attempt timeout -> forwarder fails over to 127.0.0.1!
    now += std::chrono::milliseconds(1600);
    dev->poll_nat_for_test();
    rlen = -1;
    for (int i = 0; i < 20; ++i) {
        rlen = recvfrom(host_dns, reinterpret_cast<char*>(req_buf), sizeof(req_buf), 0,
                        reinterpret_cast<sockaddr*>(&nat_ep), &nat_ep_len);
        if (rlen > 0) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    REQUIRE(rlen == static_cast<int>(query.size()));
    reply.assign(req_buf, req_buf + rlen);
    reply[2] |= 0x80u;
    REQUIRE(sendto(host_dns, reinterpret_cast<const char*>(reply.data()), static_cast<int>(reply.size()), 0,
                   reinterpret_cast<const sockaddr*>(&nat_ep), nat_ep_len) == static_cast<int>(reply.size()));

    delivered.reset();
    for (int attempt = 0; attempt < 25 && !delivered.has_value(); ++attempt) {
        dev->poll_nat_for_test();
        delivered = dev->pop_rx_frame_for_test();
        if (!delivered.has_value()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }
    REQUIRE(delivered.has_value());
    REQUIRE((*delivered)[42] == 0x55u);
    REQUIRE((*delivered)[43] == 0x66u);

    // IPv6-only host resolvers fall back cleanly to fallback_dns (logging once, no crash).
    qiv::devices::QivNetConfig ipv6_only_cfg{};
    ipv6_only_cfg.fallback_dns = parse_ipv4("127.0.0.1");
    ipv6_only_cfg.upstream_dns_port = host_dns_port;
    auto dev2_res = qiv::devices::QivNetDevice::create_for_test(
        ring_mem,
        aux_mem,
        ipv6_only_cfg,
        [](std::string&) -> std::optional<std::vector<uint32_t>> {
            return std::vector<uint32_t>{parse_ipv4("203.0.113.7")};
        },
        [&]() { return now; });
    REQUIRE(dev2_res.has_value());
    (*dev2_res)->set_host_resolvers_for_test({}, /*ipv6_only=*/true);
    (*dev2_res)->process_tx_frame_for_test(f);
    rlen = -1;
    for (int i = 0; i < 20; ++i) {
        rlen = recvfrom(host_dns, reinterpret_cast<char*>(req_buf), sizeof(req_buf), 0,
                        reinterpret_cast<sockaddr*>(&nat_ep), &nat_ep_len);
        if (rlen > 0) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    REQUIRE(rlen == static_cast<int>(query.size()));
}

#if defined(QIV_ENABLE_TEST_HOOKS)
TEST_CASE("QivNetDevice worker exception marks device failed, closes NAT sockets, and leaves QivAdbBridge healthy",
          "[devices][net][f14]") {
    struct alignas(64) AlignedBlock {
        uint8_t b[64]{};
    };
    std::vector<AlignedBlock> net_ring_blocks((QIV_NET_RING_TOTAL_SIZE + 63u) / 64u);
    std::vector<AlignedBlock> net_aux_blocks((QIV_NET_AUX_SIZE + 63u) / 64u);
    std::vector<AlignedBlock> adb_ring_blocks((QIV_ADB_RING_SHMEM_SIZE + 63u) / 64u);
    std::vector<AlignedBlock> adb_aux_blocks((4096u + 63u) / 64u);

    auto net_res = qiv::devices::QivNetDevice::create_for_test(
        std::span<uint8_t>(reinterpret_cast<uint8_t*>(net_ring_blocks.data()), QIV_NET_RING_TOTAL_SIZE),
        std::span<uint8_t>(reinterpret_cast<uint8_t*>(net_aux_blocks.data()), QIV_NET_AUX_SIZE),
        qiv::devices::QivNetConfig{},
        [](std::string&) -> std::optional<std::vector<uint32_t>> {
            return std::vector<uint32_t>{parse_ipv4("203.0.113.7")};
        });
    REQUIRE(net_res.has_value());
    auto net = std::move(*net_res);

    auto adb_res = qiv::devices::QivAdbBridge::create_for_test(
        std::span<uint8_t>(reinterpret_cast<uint8_t*>(adb_ring_blocks.data()), QIV_ADB_RING_SHMEM_SIZE),
        std::span<uint8_t>(reinterpret_cast<uint8_t*>(adb_aux_blocks.data()), 4096u),
        qiv::devices::QivAdbConfig{.port = 0});
    REQUIRE(adb_res.has_value());
    auto adb = std::move(*adb_res);

    net->start();
    adb->start();
    REQUIRE_FALSE(net->is_failed());
    REQUIRE_FALSE(adb->is_failed());

    // Open a real NAT UDP socket through the live worker thread before injecting the fault.
    const uint32_t src_ip = parse_ipv4("10.0.2.15");
    const uint32_t dst_ip = parse_ipv4("198.51.100.42");
    std::vector<uint8_t> udp_frame(14u + 20u + 8u + 4u, 0u);
    udp_frame[12] = 0x08u; udp_frame[13] = 0x00u; udp_frame[14] = 0x45u;
    udp_frame[17] = 32u; udp_frame[22] = 64u; udp_frame[23] = 17u;
    udp_frame[26] = static_cast<uint8_t>((src_ip >> 24) & 0xFFu);
    udp_frame[27] = static_cast<uint8_t>((src_ip >> 16) & 0xFFu);
    udp_frame[28] = static_cast<uint8_t>((src_ip >> 8) & 0xFFu);
    udp_frame[29] = static_cast<uint8_t>(src_ip & 0xFFu);
    udp_frame[30] = static_cast<uint8_t>((dst_ip >> 24) & 0xFFu);
    udp_frame[31] = static_cast<uint8_t>((dst_ip >> 16) & 0xFFu);
    udp_frame[32] = static_cast<uint8_t>((dst_ip >> 8) & 0xFFu);
    udp_frame[33] = static_cast<uint8_t>(dst_ip & 0xFFu);
    udp_frame[34] = static_cast<uint8_t>(44100u >> 8);
    udp_frame[35] = static_cast<uint8_t>(44100u & 0xFFu);
    udp_frame[36] = static_cast<uint8_t>(9000u >> 8);
    udp_frame[37] = static_cast<uint8_t>(9000u & 0xFFu);
    udp_frame[39] = 12u;
    REQUIRE(net->push_tx_frame_for_test(udp_frame));
    for (int i = 0; i < 200 && net->active_sockets() == 0u; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    REQUIRE(net->active_sockets() == 1u);

    // Inject std::bad_alloc in QivNetDevice worker: process must survive, device must report
    // failed, close all open NAT sockets, and leave sibling QivAdbBridge fully functional.
    net->set_worker_fault_for_test(true);
    for (int i = 0; i < 200 && !net->is_failed(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    REQUIRE(net->is_failed());
    REQUIRE(net->active_sockets() == 0u);

    // Sibling QivAdbBridge must still accept a client cleanly.
    auto* adb_ctrl = reinterpret_cast<QivAdbControlPage*>(adb->aux_host_ptr());
    SOCKET c = WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, nullptr, 0, WSA_FLAG_NO_HANDLE_INHERIT);
    REQUIRE(c != INVALID_SOCKET);
    sockaddr_in sa{};
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sa.sin_port = htons(adb->bound_port());
    REQUIRE(connect(c, reinterpret_cast<const sockaddr*>(&sa), sizeof(sa)) == 0);
    for (int i = 0; i < 200 && std::atomic_ref<uint32_t>(adb_ctrl->host_connected).load() == 0u; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    REQUIRE(std::atomic_ref<uint32_t>(adb_ctrl->host_connected).load() == 1u);
    REQUIRE_FALSE(adb->is_failed());
    closesocket(c);

    net->stop();
    adb->stop();
}
#endif

TEST_CASE("IPv6 fast-fallback enforces RFC 4443 suppressions, MTU truncation, and valid ICMPv6 checksums",
          "[devices][net][ipv6]") {
    using namespace qiv::devices;

    const std::array<uint8_t, 6> kGwMac{0x52u, 0x54u, 0x00u, 0x12u, 0x34u, 0x02u};
    const std::array<uint8_t, 6> kGuestMac{0x52u, 0x54u, 0x00u, 0x12u, 0x34u, 0x15u};
    const std::array<uint8_t, 16> kExpectedGwIp{
        0xFEu, 0x80u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
        0x50u, 0x54u, 0x00u, 0xFFu, 0xFEu, 0x12u, 0x34u, 0x02u};
    REQUIRE(make_link_local_ipv6_from_mac(kGwMac) == kExpectedGwIp);

    const std::array<uint8_t, 16> kGuestSrcIp{
        0xFEu, 0x80u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
        0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x01u};
    const std::array<uint8_t, 16> kMetaDstIp{
        0x2Au, 0x03u, 0x28u, 0x80u, 0xF1u, 0x2Fu, 0x00u, 0x83u,
        0xFAu, 0xCEu, 0xB0u, 0x0Cu, 0x00u, 0x00u, 0x25u, 0xDEu};

    auto build_ipv6_frame = [&](std::span<const uint8_t, 6> dst_mac,
                                std::span<const uint8_t, 6> src_mac,
                                std::span<const uint8_t, 16> src_ip,
                                std::span<const uint8_t, 16> dst_ip,
                                uint8_t next_hdr,
                                std::span<const uint8_t> payload) {
        std::vector<uint8_t> f(14u + 40u + payload.size(), 0u);
        std::memcpy(f.data(), dst_mac.data(), 6u);
        std::memcpy(f.data() + 6u, src_mac.data(), 6u);
        f[12] = 0x86u;
        f[13] = 0xDDu;
        f[14] = 0x60u; // IPv6 version 6
        const uint16_t plen = static_cast<uint16_t>(payload.size());
        f[18] = static_cast<uint8_t>(plen >> 8);
        f[19] = static_cast<uint8_t>(plen & 0xFFu);
        f[20] = next_hdr;
        f[21] = 64u;
        std::memcpy(f.data() + 22u, src_ip.data(), 16u);
        std::memcpy(f.data() + 38u, dst_ip.data(), 16u);
        if (!payload.empty()) {
            std::memcpy(f.data() + 54u, payload.data(), payload.size());
        }
        return f;
    };

    // 1. Valid unicast IPv6 TCP SYN, UDP, and ICMPv6 Echo Request -> RejectDestUnreachable + valid reply.
    {
        std::array<uint8_t, 20> tcp_syn{};
        tcp_syn[0] = 0xC0u; tcp_syn[1] = 0x01u; // src port 49153
        tcp_syn[2] = 0x01u; tcp_syn[3] = 0xBBu; // dst port 443
        tcp_syn[12] = 0x50u;
        tcp_syn[13] = 0x02u; // SYN
        const auto syn_frame = build_ipv6_frame(kGwMac, kGuestMac, kGuestSrcIp, kMetaDstIp, 6u, tcp_syn);
        REQUIRE(classify_guest_ipv6_frame(syn_frame) == Ipv6ProbeDisposition::RejectDestUnreachable);

        std::array<uint8_t, QIV_NET_MAX_FRAME> out{};
        const size_t n = build_icmpv6_dest_unreachable(syn_frame, kGwMac, out);
        REQUIRE(n == 14u + 40u + 8u + 40u + 20u);
        REQUIRE(std::memcmp(out.data(), kGuestMac.data(), 6u) == 0);
        REQUIRE(std::memcmp(out.data() + 6u, kGwMac.data(), 6u) == 0);
        REQUIRE(out[12] == 0x86u);
        REQUIRE(out[13] == 0xDDu);
        REQUIRE((out[14] >> 4) == 6u);
        const uint16_t out_plen = static_cast<uint16_t>((static_cast<uint16_t>(out[18]) << 8) | out[19]);
        REQUIRE(out_plen == 8u + 40u + 20u);
        REQUIRE(out[20] == kIpProtoIcmpv6);
        REQUIRE(out[21] == 64u);
        REQUIRE(std::memcmp(out.data() + 22u, kExpectedGwIp.data(), 16u) == 0);
        REQUIRE(std::memcmp(out.data() + 38u, kGuestSrcIp.data(), 16u) == 0);
        REQUIRE(out[54] == kIcmpv6TypeDestUnreachable);
        REQUIRE(out[55] == kIcmpv6CodeNoRoute);
        REQUIRE(out[58] == 0u);
        REQUIRE(out[59] == 0u);
        REQUIRE(out[60] == 0u);
        REQUIRE(out[61] == 0u);
        REQUIRE(std::memcmp(out.data() + 62u, syn_frame.data() + 14u, 40u + 20u) == 0);
        // Checksum over full ICMPv6 message including its checksum field must fold to 0.
        REQUIRE(icmpv6_checksum(
                    std::span<const uint8_t, 16>(out.data() + 22u, 16u),
                    std::span<const uint8_t, 16>(out.data() + 38u, 16u),
                    std::span<const uint8_t>(out.data() + 54u, out_plen)) == 0u);

        // Output buffer too small -> fail closed returning 0.
        REQUIRE(build_icmpv6_dest_unreachable(syn_frame, kGwMac, std::span<uint8_t>(out.data(), n - 1u)) == 0u);

        // UDP and ICMPv6 Echo Request (Type 128) also get RejectDestUnreachable.
        const std::array<uint8_t, 8> udp_hdr{0xC0u, 0x02u, 0x01u, 0xBBu, 0x00u, 0x08u, 0x00u, 0x00u};
        const auto udp_frame = build_ipv6_frame(kGwMac, kGuestMac, kGuestSrcIp, kMetaDstIp, 17u, udp_hdr);
        REQUIRE(classify_guest_ipv6_frame(udp_frame) == Ipv6ProbeDisposition::RejectDestUnreachable);

        const std::array<uint8_t, 8> echo_req{128u, 0u, 0u, 0u, 0x12u, 0x34u, 0x00u, 0x01u};
        const auto echo_frame = build_ipv6_frame(kGwMac, kGuestMac, kGuestSrcIp, kMetaDstIp, kIpProtoIcmpv6, echo_req);
        REQUIRE(classify_guest_ipv6_frame(echo_frame) == Ipv6ProbeDisposition::RejectDestUnreachable);
    }

    // 2. Review Focus #1: ICMPv6 errors (Type < 128) and NDP/MLD control messages suppressed silently.
    {
        for (const uint8_t t : std::array<uint8_t, 8>{1u, 2u, 3u, 4u, 130u, 133u, 135u, 143u}) {
            const std::array<uint8_t, 8> icmp{t, 0u, 0u, 0u, 0u, 0u, 0u, 0u};
            const auto frame = build_ipv6_frame(kGwMac, kGuestMac, kGuestSrcIp, kMetaDstIp, kIpProtoIcmpv6, icmp);
            CAPTURE(t);
            REQUIRE(classify_guest_ipv6_frame(frame) == Ipv6ProbeDisposition::SuppressSilent);
            std::array<uint8_t, QIV_NET_MAX_FRAME> out{};
            REQUIRE(build_icmpv6_dest_unreachable(frame, kGwMac, out) == 0u);
        }
    }

    // 3. Review Focus #2: Multicast MAC/IPv6, unspecified :: src/dst, loopback ::1 src/dst suppressed silently.
    {
        const std::array<uint8_t, 6> kMcastMac{0x33u, 0x33u, 0x00u, 0x00u, 0x00u, 0x02u};
        const std::array<uint8_t, 16> kMcastDst{0xFFu, 0x02u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0x02u};
        const std::array<uint8_t, 16> kUnspec{};
        const std::array<uint8_t, 16> kLoopback{0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0x01u};
        const std::array<uint8_t, 8> udp_hdr{0u, 53u, 0u, 53u, 0u, 8u, 0u, 0u};

        REQUIRE(classify_guest_ipv6_frame(build_ipv6_frame(kMcastMac, kGuestMac, kGuestSrcIp, kMetaDstIp, 17u, udp_hdr)) ==
                Ipv6ProbeDisposition::SuppressSilent);
        REQUIRE(classify_guest_ipv6_frame(build_ipv6_frame(kGwMac, kMcastMac, kGuestSrcIp, kMetaDstIp, 17u, udp_hdr)) ==
                Ipv6ProbeDisposition::SuppressSilent);
        REQUIRE(classify_guest_ipv6_frame(build_ipv6_frame(kGwMac, kGuestMac, kGuestSrcIp, kMcastDst, 17u, udp_hdr)) ==
                Ipv6ProbeDisposition::SuppressSilent);
        REQUIRE(classify_guest_ipv6_frame(build_ipv6_frame(kGwMac, kGuestMac, kUnspec, kMetaDstIp, 17u, udp_hdr)) ==
                Ipv6ProbeDisposition::SuppressSilent);
        REQUIRE(classify_guest_ipv6_frame(build_ipv6_frame(kGwMac, kGuestMac, kLoopback, kMetaDstIp, 17u, udp_hdr)) ==
                Ipv6ProbeDisposition::SuppressSilent);
        REQUIRE(classify_guest_ipv6_frame(build_ipv6_frame(kGwMac, kGuestMac, kGuestSrcIp, kLoopback, 17u, udp_hdr)) ==
                Ipv6ProbeDisposition::SuppressSilent);
        REQUIRE(classify_guest_ipv6_frame(build_ipv6_frame(kGwMac, kGuestMac, kGuestSrcIp, kUnspec, 17u, udp_hdr)) ==
                Ipv6ProbeDisposition::SuppressSilent);
    }

    // 4. Review Focus #3: Oversized 1500 B invoking frame clamped to 1280 B IPv6 MTU; malformed lengths rejected.
    {
        std::vector<uint8_t> big_payload(1446u, 0x5Au);
        const auto big_frame = build_ipv6_frame(kGwMac, kGuestMac, kGuestSrcIp, kMetaDstIp, 17u, big_payload);
        REQUIRE(big_frame.size() == 1500u);
        REQUIRE(classify_guest_ipv6_frame(big_frame) == Ipv6ProbeDisposition::RejectDestUnreachable);

        std::array<uint8_t, QIV_NET_MAX_FRAME> out{};
        const size_t n = build_icmpv6_dest_unreachable(big_frame, kGwMac, out);
        REQUIRE(n == 14u + kIpv6MinMtu);
        const uint16_t out_plen = static_cast<uint16_t>((static_cast<uint16_t>(out[18]) << 8) | out[19]);
        REQUIRE(out_plen == 8u + kIpv6MaxInvokedBytes);
        REQUIRE(icmpv6_checksum(
                    std::span<const uint8_t, 16>(out.data() + 22u, 16u),
                    std::span<const uint8_t, 16>(out.data() + 38u, 16u),
                    std::span<const uint8_t>(out.data() + 54u, out_plen)) == 0u);

        // Forged over-declared payload_len -> Malformed.
        auto forged = build_ipv6_frame(kGwMac, kGuestMac, kGuestSrcIp, kMetaDstIp, 17u, std::array<uint8_t, 8>{});
        forged[18] = 0xFFu;
        forged[19] = 0xFFu;
        REQUIRE(classify_guest_ipv6_frame(forged) == Ipv6ProbeDisposition::Malformed);

        // Truncated (< 54 B) and wrong IP version -> Malformed.
        REQUIRE(classify_guest_ipv6_frame(std::span<const uint8_t>(forged.data(), 53u)) == Ipv6ProbeDisposition::Malformed);
        auto bad_ver = build_ipv6_frame(kGwMac, kGuestMac, kGuestSrcIp, kMetaDstIp, 17u, std::array<uint8_t, 8>{});
        bad_ver[14] = 0x40u;
        REQUIRE(classify_guest_ipv6_frame(bad_ver) == Ipv6ProbeDisposition::Malformed);
    }

    // 5. Review Focus #4: Extension headers (ICMPv6 error behind HbH+DestOpt, fragments, >8 hops, truncated).
    {
        // Hop-by-Hop (0) -> DestOpt (60) -> ICMPv6 Error (58, Type 1) => SuppressSilent.
        std::vector<uint8_t> chained(8u + 8u + 8u, 0u);
        chained[0] = 60u; chained[1] = 0u; // HbH len=8 -> DestOpt
        chained[8] = kIpProtoIcmpv6; chained[9] = 0u; // DestOpt len=8 -> ICMPv6
        chained[16] = 1u; // ICMPv6 Dest Unreachable error
        REQUIRE(classify_guest_ipv6_frame(build_ipv6_frame(kGwMac, kGuestMac, kGuestSrcIp, kMetaDstIp, 0u, chained)) ==
                Ipv6ProbeDisposition::SuppressSilent);

        // Non-first Fragment (NextHdr=44, offset=8 -> byte 2..3 = 0x0008) => SuppressSilent.
        std::array<uint8_t, 16> non_first_frag{};
        non_first_frag[0] = 6u; // TCP
        non_first_frag[2] = 0x00u;
        non_first_frag[3] = 0x08u; // non-zero fragment offset
        REQUIRE(classify_guest_ipv6_frame(build_ipv6_frame(kGwMac, kGuestMac, kGuestSrcIp, kMetaDstIp, 44u, non_first_frag)) ==
                Ipv6ProbeDisposition::SuppressSilent);

        // First Fragment (offset=0, M=1 -> 0x0001) carrying TCP => RejectDestUnreachable.
        std::array<uint8_t, 28> first_frag{};
        first_frag[0] = 6u; // TCP
        first_frag[3] = 0x01u; // M=1, offset=0
        REQUIRE(classify_guest_ipv6_frame(build_ipv6_frame(kGwMac, kGuestMac, kGuestSrcIp, kMetaDstIp, 44u, first_frag)) ==
                Ipv6ProbeDisposition::RejectDestUnreachable);

        // 9 chained DestOpt headers (> kIpv6MaxExtHeaderHops) => SuppressSilent.
        std::vector<uint8_t> nine_hops(9u * 8u + 8u, 0u);
        for (size_t i = 0u; i < 9u; ++i) {
            nine_hops[i * 8u] = (i + 1u < 9u) ? 60u : 17u;
            nine_hops[i * 8u + 1u] = 0u;
        }
        REQUIRE(classify_guest_ipv6_frame(build_ipv6_frame(kGwMac, kGuestMac, kGuestSrcIp, kMetaDstIp, 60u, nine_hops)) ==
                Ipv6ProbeDisposition::SuppressSilent);

        // Truncated extension header claiming hdr_ext_len = 10 (88 bytes) in 8-byte payload => Malformed.
        std::array<uint8_t, 8> trunc_ext{6u, 10u, 0u, 0u, 0u, 0u, 0u, 0u};
        REQUIRE(classify_guest_ipv6_frame(build_ipv6_frame(kGwMac, kGuestMac, kGuestSrcIp, kMetaDstIp, 0u, trunc_ext)) ==
                Ipv6ProbeDisposition::Malformed);
    }
}

TEST_CASE("QivNetDevice answers unicast IPv6 probes with rate-limited ICMPv6 unreachable and zero host sockets",
          "[devices][net][ipv6]") {
    using namespace qiv::devices;

    const std::array<uint8_t, 6> kGwMac{0x52u, 0x54u, 0x00u, 0x12u, 0x34u, 0x02u};
    const std::array<uint8_t, 6> kGuestMac{0x52u, 0x54u, 0x00u, 0x12u, 0x34u, 0x15u};
    const std::array<uint8_t, 6> kMcastMac{0x33u, 0x33u, 0x00u, 0x00u, 0x00u, 0x02u};
    const std::array<uint8_t, 16> kGuestSrcIp{
        0xFEu, 0x80u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
        0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x01u};
    const std::array<uint8_t, 16> kPublicDstIp{
        0x20u, 0x01u, 0x48u, 0x60u, 0x48u, 0x60u, 0x00u, 0x00u,
        0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x88u, 0x88u};
    const std::array<uint8_t, 16> kMcastAllRouters{
        0xFFu, 0x02u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
        0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x02u};

    auto make_ipv6 = [&](std::span<const uint8_t, 6> dst_mac,
                         std::span<const uint8_t, 16> dst_ip,
                         uint8_t next_hdr,
                         std::span<const uint8_t> payload) {
        std::vector<uint8_t> f(14u + 40u + payload.size(), 0u);
        std::memcpy(f.data(), dst_mac.data(), 6u);
        std::memcpy(f.data() + 6u, kGuestMac.data(), 6u);
        f[12] = 0x86u;
        f[13] = 0xDDu;
        f[14] = 0x60u;
        const uint16_t plen = static_cast<uint16_t>(payload.size());
        f[18] = static_cast<uint8_t>(plen >> 8);
        f[19] = static_cast<uint8_t>(plen & 0xFFu);
        f[20] = next_hdr;
        f[21] = 64u;
        std::memcpy(f.data() + 22u, kGuestSrcIp.data(), 16u);
        std::memcpy(f.data() + 38u, dst_ip.data(), 16u);
        if (!payload.empty()) {
            std::memcpy(f.data() + 54u, payload.data(), payload.size());
        }
        return f;
    };

    std::array<uint8_t, 20> tcp_syn{};
    tcp_syn[0] = 0xC1u; tcp_syn[1] = 0x10u;
    tcp_syn[2] = 0x01u; tcp_syn[3] = 0xBBu;
    tcp_syn[12] = 0x50u; tcp_syn[13] = 0x02u;
    const auto unicast_syn = make_ipv6(kGwMac, kPublicDstIp, 6u, tcp_syn);

    const std::array<uint8_t, 8> rs_payload{133u, 0u, 0u, 0u, 0u, 0u, 0u, 0u};
    const auto multicast_rs = make_ipv6(kMcastMac, kMcastAllRouters, kIpProtoIcmpv6, rs_payload);

    const std::array<uint8_t, 8> err_payload{1u, 0u, 0u, 0u, 0u, 0u, 0u, 0u};
    const auto icmp_err = make_ipv6(kGwMac, kPublicDstIp, kIpProtoIcmpv6, err_payload);

    std::vector<uint8_t> truncated_ipv6(20u, 0u);
    truncated_ipv6[12] = 0x86u;
    truncated_ipv6[13] = 0xDDu;

    // 1. classify_guest_eth_frame routes IPv6 frames properly.
    REQUIRE(classify_guest_eth_frame(unicast_syn) == EthFrameClass::Ipv6);
    REQUIRE(classify_guest_eth_frame(multicast_rs) == EthFrameClass::Unsupported);
    REQUIRE(classify_guest_eth_frame(icmp_err) == EthFrameClass::Unsupported);
    REQUIRE(classify_guest_eth_frame(truncated_ipv6) == EthFrameClass::Malformed);

    // 2. QivNetDevice synthesizes ICMPv6 Destination Unreachable with 0 host sockets opened.
    struct alignas(64) Aligned64 {
        uint8_t b[64]{};
    };
    std::vector<Aligned64> ring_blocks((QIV_NET_RING_TOTAL_SIZE + 63u) / 64u);
    std::vector<Aligned64> aux_blocks((QIV_NET_AUX_SIZE + 63u) / 64u);
    std::span<uint8_t> ring_mem(reinterpret_cast<uint8_t*>(ring_blocks.data()), QIV_NET_RING_TOTAL_SIZE);
    std::span<uint8_t> aux_mem(reinterpret_cast<uint8_t*>(aux_blocks.data()), QIV_NET_AUX_SIZE);

    QivNetConfig cfg{};
    cfg.ipv6_rejects_per_sec = 4u;
    cfg.ipv6_reject_burst = 6u;
    auto now = std::chrono::steady_clock::now();

    auto dev_res = QivNetDevice::create_for_test(
        ring_mem,
        aux_mem,
        cfg,
        [](std::string&) -> std::optional<std::vector<uint32_t>> {
            return std::vector<uint32_t>{parse_ipv4("203.0.113.7")};
        },
        [&]() { return now; });
    REQUIRE(dev_res.has_value());
    auto& dev = *dev_res;
    auto* ctrl = reinterpret_cast<const QivNetControlPage*>(aux_mem.data());

    dev->process_tx_frame_for_test(unicast_syn);
    auto rx = dev->pop_rx_frame_for_test();
    REQUIRE(rx.has_value());
    REQUIRE(rx->size() == 14u + 40u + 8u + 40u + 20u);
    REQUIRE((*rx)[12] == 0x86u);
    REQUIRE((*rx)[13] == 0xDDu);
    REQUIRE((*rx)[54] == kIcmpv6TypeDestUnreachable);
    REQUIRE((*rx)[55] == kIcmpv6CodeNoRoute);
    const uint16_t rx_plen = static_cast<uint16_t>((static_cast<uint16_t>((*rx)[18]) << 8) | (*rx)[19]);
    REQUIRE(icmpv6_checksum(
                std::span<const uint8_t, 16>(rx->data() + 22u, 16u),
                std::span<const uint8_t, 16>(rx->data() + 38u, 16u),
                std::span<const uint8_t>(rx->data() + 54u, rx_plen)) == 0u);
    REQUIRE(dev->rejected_ipv6_packets() == 1u);
    REQUIRE(dev->active_sockets() == 0u);
    REQUIRE_FALSE(dev->pop_rx_frame_for_test().has_value());

    // 3. Multicast RS and ICMPv6 errors are suppressed silently (no RX frame, rejected_ipv6_packets unchanged).
    dev->process_tx_frame_for_test(multicast_rs);
    dev->process_tx_frame_for_test(icmp_err);
    REQUIRE_FALSE(dev->pop_rx_frame_for_test().has_value());
    REQUIRE(dev->rejected_ipv6_packets() == 1u);
    REQUIRE(dev->active_sockets() == 0u);

    // 4. Review Focus #5: Token bucket flood cap (burst=6, rate=4/s) and refill after +1s.
    std::vector<Aligned64> flood_ring((QIV_NET_RING_TOTAL_SIZE + 63u) / 64u);
    std::vector<Aligned64> flood_aux((QIV_NET_AUX_SIZE + 63u) / 64u);
    std::span<uint8_t> flood_ring_mem(reinterpret_cast<uint8_t*>(flood_ring.data()), QIV_NET_RING_TOTAL_SIZE);
    std::span<uint8_t> flood_aux_mem(reinterpret_cast<uint8_t*>(flood_aux.data()), QIV_NET_AUX_SIZE);

    auto flood_res = QivNetDevice::create_for_test(
        flood_ring_mem,
        flood_aux_mem,
        cfg,
        [](std::string&) -> std::optional<std::vector<uint32_t>> {
            return std::vector<uint32_t>{parse_ipv4("203.0.113.7")};
        },
        [&]() { return now; });
    REQUIRE(flood_res.has_value());
    auto& flood = *flood_res;
    auto* flood_ctrl = reinterpret_cast<const QivNetControlPage*>(flood_aux_mem.data());

    for (int i = 0; i < 10; ++i) {
        flood->process_tx_frame_for_test(unicast_syn);
    }
    size_t rx_count = 0u;
    while (flood->pop_rx_frame_for_test().has_value()) {
        ++rx_count;
    }
    REQUIRE(rx_count == 6u);
    REQUIRE(flood->rejected_ipv6_packets() == 6u);
    REQUIRE(flood_ctrl->dropped_packets == 4u);
    REQUIRE(flood->active_sockets() == 0u);

    now += std::chrono::seconds(1);
    for (int i = 0; i < 10; ++i) {
        flood->process_tx_frame_for_test(unicast_syn);
    }
    size_t refill_rx = 0u;
    while (flood->pop_rx_frame_for_test().has_value()) {
        ++refill_rx;
    }
    REQUIRE(refill_rx == 4u);
    REQUIRE(flood->rejected_ipv6_packets() == 10u);
    REQUIRE(flood_ctrl->dropped_packets == 10u);
    REQUIRE(flood->active_sockets() == 0u);
    REQUIRE(ctrl->dropped_packets == 2u);
}

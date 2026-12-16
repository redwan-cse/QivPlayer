// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "devices/host_address_set.hpp"
#include "devices/qiv_net.hpp"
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

    const auto to_host = build_udp(parse_ipv4("10.0.2.15"), parse_ipv4("203.0.113.7"), 40000u, 8080u);
    REQUIRE(qiv::devices::classify_guest_eth_frame(
                to_host, true, true, parse_ipv4("10.0.2.2"), parse_ipv4("10.0.2.3"), 0u, &host) ==
            qiv::devices::EthFrameClass::BlockedSsrf);

    const auto to_peer = build_udp(parse_ipv4("10.0.2.15"), parse_ipv4("203.0.113.8"), 40000u, 8080u);
    REQUIRE(qiv::devices::classify_guest_eth_frame(
                to_peer, true, true, parse_ipv4("10.0.2.2"), parse_ipv4("10.0.2.3"), 0u, &host) ==
            qiv::devices::EthFrameClass::Ipv4Udp);

    // Virtual DNS & gateway remain non-egress even when host addresses are checked.
    const auto to_vdns = build_udp(parse_ipv4("10.0.2.15"), parse_ipv4("10.0.2.3"), 40001u, 53u);
    REQUIRE(qiv::devices::classify_guest_eth_frame(
                to_vdns, true, true, parse_ipv4("10.0.2.2"), parse_ipv4("10.0.2.3"), 0u, &host) ==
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

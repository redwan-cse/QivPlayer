// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <qiv/abi/qiv_net_abi.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

namespace qiv::devices {

inline constexpr uint16_t kEtherTypeIpv6 = 0x86DDu;
inline constexpr uint8_t kIpProtoIcmpv6 = 58u;
inline constexpr size_t kIpv6EthHeaderBytes = 14u;
inline constexpr size_t kIpv6HeaderBytes = 40u;
inline constexpr size_t kIcmpv6HeaderBytes = 8u;
inline constexpr size_t kIpv6MinMtu = 1280u;
inline constexpr size_t kIpv6MaxInvokedBytes = kIpv6MinMtu - kIpv6HeaderBytes - kIcmpv6HeaderBytes; // 1232
inline constexpr uint8_t kIcmpv6TypeDestUnreachable = 1u;
inline constexpr uint8_t kIcmpv6CodeNoRoute = 0u;
inline constexpr uint32_t kIpv6MaxExtHeaderHops = 8u;

enum class Ipv6ProbeDisposition : uint8_t {
    Malformed = 0,
    SuppressSilent,
    RejectDestUnreachable,
};

namespace detail {

[[nodiscard]] inline uint16_t ipv6_rd_be16(const uint8_t* p) noexcept {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

inline void ipv6_wr_be16(uint8_t* p, uint16_t v) noexcept {
    p[0] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    p[1] = static_cast<uint8_t>(v & 0xFFu);
}

[[nodiscard]] inline uint32_t ipv6_checksum_partial(std::span<const uint8_t> data) noexcept {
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

[[nodiscard]] inline uint16_t ipv6_checksum_fold(uint32_t sum) noexcept {
    while ((sum >> 16) != 0u) {
        sum = (sum & 0xFFFFu) + (sum >> 16);
    }
    return static_cast<uint16_t>(~sum & 0xFFFFu);
}

[[nodiscard]] inline bool ipv6_is_unspecified(std::span<const uint8_t, 16> addr) noexcept {
    uint8_t acc = 0u;
    for (const uint8_t b : addr) {
        acc |= b;
    }
    return acc == 0u;
}

[[nodiscard]] inline bool ipv6_is_loopback(std::span<const uint8_t, 16> addr) noexcept {
    uint8_t hi = 0u;
    for (size_t i = 0u; i < 15u; ++i) {
        hi |= addr[i];
    }
    return hi == 0u && addr[15] == 1u;
}

[[nodiscard]] inline bool ipv6_is_multicast(std::span<const uint8_t, 16> addr) noexcept {
    return addr[0] == 0xFFu;
}

[[nodiscard]] inline bool icmpv6_type_is_suppressed(uint8_t icmp_type) noexcept {
    // RFC 4443 §2.4(e.1): never send ICMPv6 errors in response to ICMPv6 error messages (0..127).
    if (icmp_type < 128u) {
        return true;
    }
    // Suppress Neighbor Discovery (RS/RA/NS/NA/Redirect: 133..137) and MLD (130..132, 143).
    if ((icmp_type >= 130u && icmp_type <= 137u) || icmp_type == 143u) {
        return true;
    }
    return false;
}

} // namespace detail

// Derives a link-local IPv6 address (fe80::/64) from a 48-bit MAC using Modified EUI-64 (RFC 4291 App. A).
[[nodiscard]] inline std::array<uint8_t, 16> make_link_local_ipv6_from_mac(
    std::span<const uint8_t, 6> mac) noexcept {
    return std::array<uint8_t, 16>{
        0xFEu, 0x80u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
        static_cast<uint8_t>(mac[0] ^ 0x02u), mac[1], mac[2],
        0xFFu, 0xFEu,
        mac[3], mac[4], mac[5],
    };
}

// Computes RFC 4443 §2.3 / RFC 8200 §8.1 ICMPv6 checksum including IPv6 pseudo-header.
[[nodiscard]] inline uint16_t icmpv6_checksum(
    std::span<const uint8_t, 16> src_ip,
    std::span<const uint8_t, 16> dst_ip,
    std::span<const uint8_t> icmpv6_msg) noexcept {
    uint32_t sum = 0u;
    sum += detail::ipv6_checksum_partial(src_ip);
    sum += detail::ipv6_checksum_partial(dst_ip);
    const uint32_t upper_len = static_cast<uint32_t>(icmpv6_msg.size());
    sum += (upper_len >> 16) & 0xFFFFu;
    sum += upper_len & 0xFFFFu;
    sum += static_cast<uint32_t>(kIpProtoIcmpv6);
    sum += detail::ipv6_checksum_partial(icmpv6_msg);
    return detail::ipv6_checksum_fold(sum);
}

// Validates a guest Ethernet IPv6 frame and determines RFC 4443 §2.4 fast-fallback disposition.
[[nodiscard]] inline Ipv6ProbeDisposition classify_guest_ipv6_frame(
    std::span<const uint8_t> eth_frame) noexcept {
    constexpr size_t kMinFrameBytes = kIpv6EthHeaderBytes + kIpv6HeaderBytes; // 54
    if (eth_frame.size() < kMinFrameBytes || eth_frame.size() > QIV_NET_MAX_FRAME) {
        return Ipv6ProbeDisposition::Malformed;
    }
    if (detail::ipv6_rd_be16(eth_frame.data() + 12u) != kEtherTypeIpv6) {
        return Ipv6ProbeDisposition::Malformed;
    }
    if ((eth_frame[kIpv6EthHeaderBytes] >> 4) != 6u) {
        return Ipv6ProbeDisposition::Malformed;
    }

    const size_t payload_len = static_cast<size_t>(detail::ipv6_rd_be16(eth_frame.data() + 18u));
    if (payload_len > eth_frame.size() - kMinFrameBytes) {
        return Ipv6ProbeDisposition::Malformed;
    }
    const size_t ip_end = kMinFrameBytes + payload_len;

    // Never reply to L2 multicast/broadcast frames (e.g. 33:33:xx:xx:xx:xx NDP/MLD/mDNS)
    // or frames claiming a multicast/broadcast source MAC (RFC 4443 §2.4(e.4)).
    if ((eth_frame[0] & 0x01u) != 0u || (eth_frame[6] & 0x01u) != 0u) {
        return Ipv6ProbeDisposition::SuppressSilent;
    }

    const std::span<const uint8_t, 16> src_ip(eth_frame.data() + 22u, 16u);
    const std::span<const uint8_t, 16> dst_ip(eth_frame.data() + 38u, 16u);
    // RFC 4443 §2.4(e.3)-(e.4): never send ICMPv6 errors for multicast, unspecified, or loopback endpoints.
    if (detail::ipv6_is_unspecified(src_ip) || detail::ipv6_is_multicast(src_ip) || detail::ipv6_is_loopback(src_ip) ||
        detail::ipv6_is_unspecified(dst_ip) || detail::ipv6_is_multicast(dst_ip) || detail::ipv6_is_loopback(dst_ip)) {
        return Ipv6ProbeDisposition::SuppressSilent;
    }

    // Walk bounded IPv6 extension headers (Hop-by-Hop=0, Routing=43, Fragment=44, DestOpt=60).
    uint8_t next_hdr = eth_frame[20u];
    size_t pos = kMinFrameBytes;
    uint32_t hops = 0u;
    while (next_hdr == 0u || next_hdr == 43u || next_hdr == 44u || next_hdr == 60u) {
        if (hops >= kIpv6MaxExtHeaderHops) {
            return Ipv6ProbeDisposition::SuppressSilent;
        }
        ++hops;
        if (next_hdr == 44u) {
            // IPv6 Fragment Header (RFC 8200 §4.5): fixed 8 bytes.
            if (ip_end - pos < 8u) {
                return Ipv6ProbeDisposition::Malformed;
            }
            const uint8_t frag_next = eth_frame[pos];
            const uint16_t frag_off_flags = detail::ipv6_rd_be16(eth_frame.data() + pos + 2u);
            const uint16_t frag_offset = static_cast<uint16_t>(frag_off_flags & 0xFFF8u);
            // RFC 4443 §2.4(e.5): never send ICMPv6 errors for non-initial fragments.
            if (frag_offset != 0u) {
                return Ipv6ProbeDisposition::SuppressSilent;
            }
            pos += 8u;
            next_hdr = frag_next;
        } else {
            if (ip_end - pos < 2u) {
                return Ipv6ProbeDisposition::Malformed;
            }
            const uint8_t ext_next = eth_frame[pos];
            const size_t ext_len = (static_cast<size_t>(eth_frame[pos + 1u]) + 1u) * 8u;
            if (ext_len > ip_end - pos) {
                return Ipv6ProbeDisposition::Malformed;
            }
            pos += ext_len;
            next_hdr = ext_next;
        }
    }

    if (next_hdr == kIpProtoIcmpv6) {
        if (ip_end - pos < 4u) {
            return Ipv6ProbeDisposition::Malformed;
        }
        if (detail::icmpv6_type_is_suppressed(eth_frame[pos])) {
            return Ipv6ProbeDisposition::SuppressSilent;
        }
    }

    return Ipv6ProbeDisposition::RejectDestUnreachable;
}

// Builds an Ethernet + IPv6 + ICMPv6 Destination Unreachable (Type 1, Code 0) frame into out_eth_frame.
// Returns synthesized Ethernet frame byte length, or 0 if suppressed/malformed/output too small.
[[nodiscard]] inline size_t build_icmpv6_dest_unreachable(
    std::span<const uint8_t> invoking_eth_frame,
    std::span<const uint8_t, 6> gateway_mac,
    std::span<uint8_t> out_eth_frame) noexcept {
    if (classify_guest_ipv6_frame(invoking_eth_frame) != Ipv6ProbeDisposition::RejectDestUnreachable) {
        return 0u;
    }

    const size_t orig_payload_len = static_cast<size_t>(detail::ipv6_rd_be16(invoking_eth_frame.data() + 18u));
    const size_t orig_ip_len = kIpv6HeaderBytes + orig_payload_len;
    constexpr size_t kReplyHeadersBytes = kIpv6EthHeaderBytes + kIpv6HeaderBytes + kIcmpv6HeaderBytes; // 62
    constexpr size_t kFrameCapInvoked =
        (QIV_NET_MAX_FRAME > kReplyHeadersBytes) ? (QIV_NET_MAX_FRAME - kReplyHeadersBytes) : 0u;
    const size_t max_invoked = std::min<size_t>(kIpv6MaxInvokedBytes, kFrameCapInvoked);
    const size_t invoked_len = std::min<size_t>(orig_ip_len, max_invoked);
    const size_t icmp_len = kIcmpv6HeaderBytes + invoked_len;
    const size_t total_eth_len = kIpv6EthHeaderBytes + kIpv6HeaderBytes + icmp_len;

    if (out_eth_frame.size() < total_eth_len) {
        return 0u;
    }

    const auto gw_ipv6 = make_link_local_ipv6_from_mac(gateway_mac);
    const std::span<const uint8_t, 16> guest_src_ip(invoking_eth_frame.data() + 22u, 16u);

    // Ethernet header: dst = guest src MAC, src = gateway MAC, EtherType = 0x86DD.
    std::memcpy(out_eth_frame.data() + 0u, invoking_eth_frame.data() + 6u, 6u);
    std::memcpy(out_eth_frame.data() + 6u, gateway_mac.data(), 6u);
    detail::ipv6_wr_be16(out_eth_frame.data() + 12u, kEtherTypeIpv6);

    // IPv6 header (40 bytes).
    out_eth_frame[14u] = 0x60u;
    out_eth_frame[15u] = 0x00u;
    out_eth_frame[16u] = 0x00u;
    out_eth_frame[17u] = 0x00u;
    detail::ipv6_wr_be16(out_eth_frame.data() + 18u, static_cast<uint16_t>(icmp_len));
    out_eth_frame[20u] = kIpProtoIcmpv6;
    out_eth_frame[21u] = 64u;
    std::memcpy(out_eth_frame.data() + 22u, gw_ipv6.data(), 16u);
    std::memcpy(out_eth_frame.data() + 38u, guest_src_ip.data(), 16u);

    // ICMPv6 Destination Unreachable (Type 1, Code 0 - No route to destination) + invoking IPv6 packet slice.
    out_eth_frame[54u] = kIcmpv6TypeDestUnreachable;
    out_eth_frame[55u] = kIcmpv6CodeNoRoute;
    out_eth_frame[56u] = 0u;
    out_eth_frame[57u] = 0u;
    out_eth_frame[58u] = 0u;
    out_eth_frame[59u] = 0u;
    out_eth_frame[60u] = 0u;
    out_eth_frame[61u] = 0u;
    std::memcpy(out_eth_frame.data() + 62u, invoking_eth_frame.data() + kIpv6EthHeaderBytes, invoked_len);

    const uint16_t csum = icmpv6_checksum(
        std::span<const uint8_t, 16>(gw_ipv6),
        guest_src_ip,
        std::span<const uint8_t>(out_eth_frame.data() + 54u, icmp_len));
    detail::ipv6_wr_be16(out_eth_frame.data() + 56u, csum);

    return total_eth_len;
}

} // namespace qiv::devices

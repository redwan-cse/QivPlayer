// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Clang libFuzzer + ASan/UBSan harness for host/devices/qiv_net_ipv6.hpp.

#include "devices/qiv_net_ipv6.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace {

constexpr std::array<uint8_t, 6> kGwMac{0x52u, 0x54u, 0x00u, 0x12u, 0x34u, 0x02u};

[[noreturn]] void fail_invariant() noexcept {
    __builtin_trap();
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    using namespace qiv::devices;

    const std::span<const uint8_t> in(data, size);
    const Ipv6ProbeDisposition disp = classify_guest_ipv6_frame(in);

    std::array<uint8_t, QIV_NET_MAX_FRAME> out{};
    const size_t out_len = build_icmpv6_dest_unreachable(in, kGwMac, out);

    // Tiny output buffer must always fail closed with 0 bytes written.
    std::array<uint8_t, 16> tiny_out{};
    if (build_icmpv6_dest_unreachable(in, kGwMac, tiny_out) != 0u) {
        fail_invariant();
    }

    if (disp != Ipv6ProbeDisposition::RejectDestUnreachable) {
        if (out_len != 0u) {
            fail_invariant();
        }
        return 0;
    }

    // Postconditions for every synthesized ICMPv6 Destination Unreachable frame.
    if (out_len < 62u || out_len > (kIpv6EthHeaderBytes + kIpv6MinMtu) || out_len > QIV_NET_MAX_FRAME) {
        fail_invariant();
    }
    if (in.size() < 54u || (in[0] & 0x01u) != 0u || (in[6] & 0x01u) != 0u || in[38] == 0xFFu) {
        fail_invariant();
    }
    if (out[12] != 0x86u || out[13] != 0xDDu || (out[14] >> 4) != 6u) {
        fail_invariant();
    }
    const uint16_t out_plen = static_cast<uint16_t>((static_cast<uint16_t>(out[18]) << 8) | out[19]);
    if (static_cast<size_t>(out_plen) != out_len - 54u) {
        fail_invariant();
    }
    if (out[20] != kIpProtoIcmpv6 || out[21] != 64u) {
        fail_invariant();
    }
    if (out[54] != kIcmpv6TypeDestUnreachable || out[55] != kIcmpv6CodeNoRoute) {
        fail_invariant();
    }
    const uint16_t verify_csum = icmpv6_checksum(
        std::span<const uint8_t, 16>(out.data() + 22u, 16u),
        std::span<const uint8_t, 16>(out.data() + 38u, 16u),
        std::span<const uint8_t>(out.data() + 54u, out_plen));
    if (verify_csum != 0u) {
        fail_invariant();
    }

    // Output buffer 1 byte shorter than required must fail closed with 0.
    if (build_icmpv6_dest_unreachable(in, kGwMac, std::span<uint8_t>(out.data(), out_len - 1u)) != 0u) {
        fail_invariant();
    }

    return 0;
}

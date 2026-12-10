// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Auto-generated from Khronos vk.xml by tools/gen_vk_codecs.py — DO NOT HAND-EDIT.
#pragma once

#include "vk_qiv_opcodes.h"

#include <cstddef>
#include <cstdint>
#include <cstring>

struct QivVkPacketHeader {
    uint32_t opcode;
    uint32_t packet_len;
    uint64_t sync_id;
};

static_assert(sizeof(QivVkPacketHeader) == 16u, "QivVkPacketHeader must be 16 bytes");

namespace qiv::gfx {

inline constexpr uint32_t kMaxVkPacketBytes = 67108864u;

[[nodiscard]] inline bool validate_vk_packet_header(
    const uint8_t* buf,
    size_t len,
    QivVkPacketHeader& out) noexcept {
    if (buf == nullptr || len < sizeof(QivVkPacketHeader)) {
        return false;
    }
    std::memcpy(&out, buf, sizeof(out));
    if (!qiv_vk_opcode_is_valid(out.opcode)) {
        return false;
    }
    if (out.packet_len < sizeof(QivVkPacketHeader) ||
        out.packet_len > kMaxVkPacketBytes ||
        out.packet_len > len) {
        return false;
    }
    return true;
}

} // namespace qiv::gfx

#ifdef VULKAN_H_
#include "vk_qiv_dispatch.hpp"
#endif // VULKAN_H_

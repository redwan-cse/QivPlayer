// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include "qiv_packet_validator_gen.hpp"

namespace qiv::gfx {

// Strictly bounds-checks every emugen wire packet (header, opcode, exact wire layout,
// embedded input-buffer slices, scalar-to-slice counts, C-string NUL termination, and
// reply allocation caps) via auto-generated validators derived from common/gfx_proto/.
[[nodiscard]] inline PacketValidation validate_emugen_packet(std::span<const uint8_t> buf) noexcept {
    return validate_generated_emugen_packet(buf);
}

} // namespace qiv::gfx

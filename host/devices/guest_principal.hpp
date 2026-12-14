// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <cstdint>

namespace qiv::devices {

struct GuestPrincipal {
    uint32_t uid = 0u;
    uint32_t tgid = 0u;
    // Android: uid = user * 100000 + app id. App ids below 10000 are system services.
    [[nodiscard]] constexpr bool is_system() const noexcept { return (uid % 100000u) < 10000u; }
    [[nodiscard]] constexpr bool operator==(const GuestPrincipal&) const noexcept = default;
};

// Who pays for a ColorBuffer: the caller, unless a system caller (the allocator HAL)
// names the app it is allocating for.
[[nodiscard]] constexpr uint32_t charge_uid(
    const GuestPrincipal& caller,
    uint32_t on_behalf_uid) noexcept {
    return (caller.is_system() && on_behalf_uid != 0u) ? on_behalf_uid : caller.uid;
}

} // namespace qiv::devices

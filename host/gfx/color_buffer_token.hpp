// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#include <bcrypt.h>
#else
#include <cerrno>
#include <sys/random.h>
#endif

#include <array>
#include <cstddef>
#include <cstdint>

namespace qiv::gfx {

struct ColorBufferToken {
    std::array<uint8_t, 16> bytes{};
};

static_assert(sizeof(ColorBufferToken) == 16u);

[[nodiscard]] inline bool token_is_zero(const ColorBufferToken& token) noexcept {
    uint8_t acc = 0u;
    for (uint8_t b : token.bytes) {
        acc = static_cast<uint8_t>(acc | b);
    }
    return acc == 0u;
}

[[nodiscard]] inline bool token_equal(
    const ColorBufferToken& a,
    const ColorBufferToken& b) noexcept {
    uint8_t diff = 0u;
    for (size_t i = 0u; i < a.bytes.size(); ++i) {
        diff = static_cast<uint8_t>(diff | (a.bytes[i] ^ b.bytes[i]));
    }
    return diff == 0u;
}

[[nodiscard]] inline bool mint_color_buffer_token(ColorBufferToken& out) noexcept {
    out.bytes.fill(0u);
    auto fill_once = [](ColorBufferToken& dst) noexcept -> bool {
#ifdef _WIN32
        return BCRYPT_SUCCESS(BCryptGenRandom(
            nullptr,
            dst.bytes.data(),
            static_cast<ULONG>(dst.bytes.size()),
            BCRYPT_USE_SYSTEM_PREFERRED_RNG));
#else
        size_t off = 0u;
        while (off < dst.bytes.size()) {
            const ssize_t got = getrandom(dst.bytes.data() + off, dst.bytes.size() - off, 0u);
            if (got < 0) {
                if (errno == EINTR) {
                    continue;
                }
                return false;
            }
            if (got == 0) {
                return false;
            }
            off += static_cast<size_t>(got);
        }
        return true;
#endif
    };

    for (uint32_t attempt = 0u; attempt < 2u; ++attempt) {
        if (!fill_once(out)) {
            out.bytes.fill(0u);
            return false;
        }
        if (!token_is_zero(out)) {
            return true;
        }
    }
    out.bytes.fill(0u);
    return false;
}

} // namespace qiv::gfx

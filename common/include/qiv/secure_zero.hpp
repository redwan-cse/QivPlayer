// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Compiler-barrier-guaranteed sensitive memory clearing (CWE-14 mitigation).
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <type_traits>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cstring>
#include <strings.h>
#endif

namespace qiv {

inline void secure_zero(void* ptr, size_t len) noexcept {
    if (ptr == nullptr || len == 0u) {
        return;
    }
#ifdef _WIN32
    ::SecureZeroMemory(ptr, len);
#elif defined(__GLIBC__) || defined(__BIONIC__) || defined(__FreeBSD__) || defined(__OpenBSD__)
    ::explicit_bzero(ptr, len);
#else
    volatile uint8_t* p = static_cast<volatile uint8_t*>(ptr);
    for (size_t i = 0u; i < len; ++i) {
        p[i] = 0u;
    }
#endif
}

template <typename T>
inline void secure_zero(std::span<T> buf) noexcept {
    static_assert(std::is_trivially_copyable_v<T>, "secure_zero requires trivially copyable elements");
    secure_zero(buf.data(), buf.size_bytes());
}

} // namespace qiv

// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <cstdint>
#include <limits>
#include <vector>

namespace qiv::memtrack {

// Matches android.hardware.memtrack.MemtrackRecord AIDL constants.
inline constexpr int32_t kFlagSmapsUnaccounted = 1 << 2;
inline constexpr int32_t kFlagPrivate = 1 << 5;

enum class QueryKind : uint8_t {
    Gl = 0,
    Graphics = 1,
    Other = 2,
};

struct PlainMemtrackRecord {
    int32_t flags = 0;
    int64_t size_in_bytes = 0;
};

[[nodiscard]] inline std::vector<PlainMemtrackRecord> build_memtrack_records(
    QueryKind kind,
    uint64_t gl_bytes,
    uint64_t gfx_bytes) {
    uint64_t bytes = 0ULL;
    if (kind == QueryKind::Gl) {
        bytes = gl_bytes;
    } else if (kind == QueryKind::Graphics) {
        bytes = gfx_bytes;
    } else {
        return {};
    }
    if (bytes == 0ULL) {
        return {};
    }
    const uint64_t clamped =
        (bytes > static_cast<uint64_t>(std::numeric_limits<int64_t>::max()))
            ? static_cast<uint64_t>(std::numeric_limits<int64_t>::max())
            : bytes;
    return {PlainMemtrackRecord{
        .flags = kFlagSmapsUnaccounted | kFlagPrivate,
        .size_in_bytes = static_cast<int64_t>(clamped),
    }};
}

} // namespace qiv::memtrack

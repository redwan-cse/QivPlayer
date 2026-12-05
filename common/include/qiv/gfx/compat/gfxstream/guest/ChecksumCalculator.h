// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <cstddef>
#include <cstdint>

namespace gfxstream::guest {

class ChecksumCalculator {
public:
    static constexpr size_t kMaxChecksumSize = 8;

    [[nodiscard]] uint32_t getVersion() const noexcept { return 0; }
    [[nodiscard]] size_t checksumByteSize() const noexcept { return 0; }
    void addBuffer(const void*, size_t) noexcept {}
    bool writeChecksum(void*, size_t) noexcept { return true; }
    bool validate(const void*, size_t) noexcept { return true; }
};

} // namespace gfxstream::guest

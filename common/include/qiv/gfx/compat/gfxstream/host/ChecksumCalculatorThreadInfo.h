// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include "gfxstream/host/ChecksumCalculator.h"

class ChecksumCalculatorThreadInfo {
public:
    static bool writeChecksum(ChecksumCalculator*, void*, size_t, void*, size_t) noexcept {
        return true;
    }
    static bool validate(ChecksumCalculator*, void*, size_t, void*, size_t) noexcept {
        return true;
    }
    static void validOrDie(ChecksumCalculator*, void*, size_t, void*, size_t, const char*) noexcept {}
};

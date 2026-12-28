// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Strictly arm64-v8a 16 KB-aligned (-Wl,-z,max-page-size=16384) workload library
// verifying Android 16 16 KB ELF loading, Digitalis ARM64 NEON/TBL + FP execution,
// and Gear-2 qiv_pcache promotion on a 4 KB host/guest kernel.

#if !defined(__aarch64__)
#error "libqiv_ps_16k must compile strictly for arm64-v8a"
#endif

#include <arm_neon.h>
#include <cstdint>

namespace {

__attribute__((noinline)) uint32_t neon_step_16k(uint32_t acc, uint32_t iter) noexcept {
    static constexpr uint8_t kRevIdx[16] = {
        15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0
    };
    const uint32x4_t va = vdupq_n_u32(acc ^ 0x5A5AA5A5u);
    const uint32_t init_b[4] = {iter + 7u, iter + 11u, iter + 13u, iter + 17u};
    const uint32x4_t vb = vld1q_u32(init_b);
    const uint8x16_t raw = vreinterpretq_u8_u32(vaddq_u32(va, vb));
    const uint8x16_t rev = vqtbl1q_u8(raw, vld1q_u8(kRevIdx));
    const uint32x4_t mixed = veorq_u32(vreinterpretq_u32_u8(rev), vshlq_n_u32(vb, 5));
    uint32_t lanes[4]{};
    vst1q_u32(lanes, mixed);
    const float fp = static_cast<float>(lanes[1] & 0xFFFFu) * 0.5f + 3.25f;
    return (lanes[0] ^ lanes[1] ^ lanes[2] ^ lanes[3]) + static_cast<uint32_t>(fp);
}

} // namespace

extern "C" uint32_t qiv_ps_16k_workload(uint32_t iters) {
    uint32_t acc = 0x2468ACE0u;
    for (uint32_t i = 0u; i < iters; ++i) {
        acc = neon_step_16k(acc, i);
    }
    return acc;
}

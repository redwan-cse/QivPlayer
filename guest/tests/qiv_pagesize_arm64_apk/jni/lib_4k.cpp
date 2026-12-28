// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Strictly arm64-v8a 4 KB-aligned (-Wl,-z,max-page-size=4096) workload library
// verifying Digitalis ARM64 NEON + FP execution and Gear-2 qiv_pcache promotion.

#if !defined(__aarch64__)
#error "libqiv_ps_4k must compile strictly for arm64-v8a"
#endif

#include <arm_neon.h>
#include <cstdint>

namespace {

__attribute__((noinline)) uint32_t neon_step_4k(uint32_t acc, uint32_t iter) noexcept {
    const uint32x4_t va = vdupq_n_u32(acc ^ 0xA5A55A5Au);
    const uint32_t init_b[4] = {iter, iter + 1u, iter + 2u, iter + 3u};
    const uint32x4_t vb = vld1q_u32(init_b);
    const uint32x4_t sum = vaddq_u32(va, vb);
    const uint32x4_t mixed = veorq_u32(sum, vshlq_n_u32(vb, 3));
    uint32_t lanes[4]{};
    vst1q_u32(lanes, mixed);
    const float fp = static_cast<float>(lanes[0] & 0xFFFFu) * 0.25f + 1.5f;
    return (lanes[0] ^ lanes[1] ^ lanes[2] ^ lanes[3]) + static_cast<uint32_t>(fp);
}

} // namespace

extern "C" uint32_t qiv_ps_4k_workload(uint32_t iters) {
    uint32_t acc = 0x13579BDFu;
    for (uint32_t i = 0u; i < iters; ++i) {
        acc = neon_step_4k(acc, i);
    }
    return acc;
}

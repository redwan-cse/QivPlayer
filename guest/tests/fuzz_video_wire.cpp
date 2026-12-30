// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Clang libFuzzer + ASan/UBSan harness for Phase 7B.5 paravirtual video wire validation,
// scatter-gather GPA checks, NV12 overflow arithmetic, and per-UID session quota accounting.

#include <qiv/abi/qiv_video_abi.h>
#include <qiv/video_wire_validation.hpp>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <vector>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    if (size < 4u) {
        return 0;
    }

    // 1. Validate raw QivVideoReq interpreted from fuzzer bytes.
    QivVideoReq req{};
    const size_t copy_n = (size < sizeof(req)) ? size : sizeof(req);
    std::memcpy(&req, data, copy_n);

    const uint32_t mask = static_cast<uint32_t>(data[0]) & 0x3Fu;
    (void)qiv::video::validate_create_req(req, mask);
    (void)qiv::video::validate_submit_req(req);
    (void)qiv::video::compute_nv12_size(req.width, req.height);

    // 2. Validate arbitrary SG page lists against bounded transfer size.
    if (size > sizeof(req)) {
        const uint8_t* sg_bytes = data + sizeof(req);
        const size_t sg_rem = size - sizeof(req);
        const size_t page_count = sg_rem / sizeof(uint64_t);
        std::vector<uint64_t> gpas(page_count);
        if (page_count > 0u) {
            std::memcpy(gpas.data(), sg_bytes, page_count * sizeof(uint64_t));
        }
        const uint32_t transfer = (req.payload_bytes > req.out_capacity_bytes)
                                      ? req.payload_bytes
                                      : req.out_capacity_bytes;
        (void)qiv::video::validate_sg_page_list(std::span<const uint64_t>(gpas), transfer);
    }

    // 3. Drive randomized acquire/release sequences through VideoSessionQuota and verify invariant.
    qiv::video::VideoSessionQuota quota;
    struct Held {
        uint32_t caller;
        uint32_t behalf;
        bool enc;
    };
    std::vector<Held> held;
    held.reserve(32u);

    for (size_t i = 0u; i + 4u <= size && i < 256u; i += 4u) {
        const uint8_t op = data[i];
        const uint32_t caller = (data[i + 1u] & 1u) ? 1046u : (10000u + static_cast<uint32_t>(data[i + 1u]));
        const uint32_t behalf = 10000u + static_cast<uint32_t>(data[i + 2u] & 0x0Fu);
        const bool enc = (data[i + 3u] & 1u) != 0u;
        if ((op & 1u) == 0u) {
            if (quota.try_acquire(caller, behalf, enc)) {
                held.push_back({caller, behalf, enc});
            }
        } else if (!held.empty()) {
            const size_t idx = static_cast<size_t>(data[i + 3u]) % held.size();
            const Held h = held[idx];
            quota.release(h.caller, h.behalf, h.enc);
            held.erase(held.begin() + static_cast<std::ptrdiff_t>(idx));
        }
        if (quota.total_sessions() != held.size() || quota.total_sessions() > QIV_VIDEO_MAX_SESSIONS) {
            __builtin_trap();
        }
    }
    for (const Held& h : held) {
        quota.release(h.caller, h.behalf, h.enc);
    }
    if (quota.total_sessions() != 0u) {
        __builtin_trap();
    }
    return 0;
}

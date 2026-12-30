// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Clang libFuzzer + ASan/UBSan harness for Phase 7B.5 paravirtual video wire validation,
// scatter-gather GPA checks, NV12 overflow arithmetic, and per-UID session quota accounting.

#include <qiv/abi/qiv_video_abi.h>
#include <qiv/abi/qiv_video_slot_state.h>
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

    // 1b. Fuzz crop clamping & bounded strided NV12 copy + kernel SG slot quarantine tracker.
    const auto crop = qiv::video::clamp_video_crop_rect(
        req.width, req.height,
        static_cast<int64_t>(static_cast<int32_t>(req.bitrate_bps)),
        static_cast<int64_t>(static_cast<int32_t>(req.fps)),
        static_cast<int64_t>(static_cast<int32_t>(req.intra_period)),
        static_cast<int64_t>(static_cast<int32_t>(req.color_aspect)));
    if (crop.right > crop.left && crop.bottom > crop.top &&
        ((crop.left | crop.top | crop.right | crop.bottom) & 1u) != 0u) {
        __builtin_trap();
    }
    if (size >= 32u) {
        const uint32_t cw = 16u + ((static_cast<uint32_t>(data[1]) & 0x0Fu) * 2u);
        const uint32_t ch = 16u + ((static_cast<uint32_t>(data[2]) & 0x0Fu) * 2u);
        const uint32_t pitch = cw + (static_cast<uint32_t>(data[3]) & 0x1Fu);
        const auto sc = qiv::video::clamp_video_crop_rect(
            cw, ch, data[4] & 0x1F, data[5] & 0x1F, data[6] & 0x3F, data[7] & 0x3F);
        std::vector<uint8_t> dst(qiv::video::compute_nv12_size(cw, ch), 0u);
        uint32_t out_b = 0u;
        const size_t split = size / 2u;
        (void)qiv::video::copy_strided_nv12_crop(
            std::span<const uint8_t>(data, split), pitch,
            std::span<const uint8_t>(data + split, size - split), pitch,
            cw, ch, sc.left, sc.top, sc.right, sc.bottom, dst, out_b);
    }
    {
        QivVideoSgSlotTracker slots{};
        qiv_video_slot_tracker_init(&slots);
        QivVideoOrphanCreateTracker orphans{};
        qiv_video_orphan_tracker_init(&orphans);
        for (size_t k = 0u; k + 2u <= size && k < 64u; k += 2u) {
            const uint64_t rid = 1ULL + static_cast<uint64_t>(data[k + 1u] & 0x0Fu);
            const uint8_t act = data[k] & 0x03u;
            if (act == 0u) {
                const int sl = qiv_video_slot_acquire(&slots, rid);
                if (sl >= 0) {
                    if ((data[k] & 0x04u) != 0u) {
                        qiv_video_slot_quarantine(&slots, sl, rid);
                    } else {
                        qiv_video_slot_complete(&slots, sl);
                    }
                }
            } else if (act == 1u) {
                int reaped = -1;
                (void)qiv_video_slot_reap_rsp(&slots, rid, &reaped);
            } else if (act == 2u) {
                (void)qiv_video_orphan_record(&orphans, rid, 1046u, 500u);
            } else {
                uint32_t u = 0u, t = 0u;
                (void)qiv_video_orphan_reap(&orphans, rid, &u, &t);
            }
        }
    }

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

// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Clang libFuzzer + ASan/UBSan harness for Phase 7B.5 paravirtual video wire validation,
// scatter-gather GPA checks, NV12 overflow arithmetic, and per-UID session quota accounting.

#include <hardware/qiv/codec2/qiv_c2_catalog.hpp>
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

    // 4. Fuzz portable Codec2 catalog, Gralloc unpack, Annex-B CSD extraction, crop & stride helpers.
    {
        const auto enabled = qiv::codec2::qiv_c2_list_enabled_codecs(mask);
        if (enabled.size() > QIV_VIDEO_CODEC_COUNT) {
            __builtin_trap();
        }
        (void)qiv::codec2::qiv_c2_find_codec_by_name("c2.qiv.avc.decoder", mask);
        (void)qiv::codec2::qiv_c2_extract_annexb_csd(std::span<const uint8_t>(data, size), (data[0] & 1u) != 0u);
        (void)qiv::codec2::qiv_c2_visible_dims(
            req.width, req.height,
            static_cast<uint16_t>(req.bitrate_bps & 0xFFFFu),
            static_cast<uint16_t>((req.bitrate_bps >> 16u) & 0xFFFFu),
            static_cast<uint16_t>(req.fps & 0xFFFFu),
            static_cast<uint16_t>(req.intra_period & 0xFFFFu),
            1280u, 720u);
        (void)qiv::codec2::qiv_c2_should_retry_submit(
            static_cast<int32_t>(req.opcode), req.flags, req.sg_slot, 8u);
        (void)qiv::codec2::qiv_c2_validate_yuv420_strides(
            req.width, req.height,
            static_cast<int32_t>(req.payload_bytes),
            static_cast<int32_t>(req.out_capacity_bytes),
            static_cast<int32_t>(req.bitrate_bps),
            static_cast<int32_t>(data[1]),
            static_cast<int32_t>(data[2]));
        if (size >= (1u + QIV_GRALLOC_HANDLE_NUM_INTS) * sizeof(int32_t)) {
            int32_t raw_ints[1 + QIV_GRALLOC_HANDLE_NUM_INTS]{};
            std::memcpy(raw_ints, data, sizeof(raw_ints));
            QivGrallocHandle gh{};
            (void)qiv::codec2::qiv_c2_unpack_gralloc_handle(
                static_cast<int32_t>(req.codec_id),
                static_cast<int32_t>(data[0] & 0x03u),
                static_cast<int32_t>(data[1] & 0x1Fu),
                raw_ints, gh);
        }
    }
    return 0;
}

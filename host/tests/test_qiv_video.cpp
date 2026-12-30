// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <catch2/catch_test_macros.hpp>

#include <qiv/abi/qiv_bus_abi.h>
#include <qiv/abi/qiv_video_abi.h>
#include <qiv/video_wire_validation.hpp>

#include <array>
#include <cstdint>
#include <cstring>
#include <vector>

namespace {

QivVideoReq make_valid_create_req(uint32_t codec_id, uint32_t w = 1920u, uint32_t h = 1080u) noexcept {
    QivVideoReq req{};
    req.req_id = 1ULL;
    req.opcode = QIV_VIDEO_OP_CREATE_SESSION;
    req.codec_id = codec_id;
    req.caller_uid = 1046u; // AID_MEDIA_CODEC
    req.caller_tgid = 500u;
    req.on_behalf_uid = 10123u;
    req.width = w;
    req.height = h;
    req.bitrate_bps = 4'000'000u;
    req.fps = 30u;
    req.intra_period = 30u;
    return req;
}

QivVideoReq make_valid_decode_surface_req(uint32_t session_id, uint32_t bytes) noexcept {
    QivVideoReq req{};
    req.req_id = 2ULL;
    req.opcode = QIV_VIDEO_OP_SUBMIT_DECODE;
    req.session_id = session_id;
    req.caller_uid = 1046u;
    req.caller_tgid = 500u;
    req.color_buffer_id = 42u;
    req.cb_token[0] = 0x5Au;
    req.sg_slot = 0u;
    req.payload_bytes = bytes;
    req.out_capacity_bytes = 0u;
    req.sg_page_count = (bytes + 4095u) / 4096u;
    return req;
}

} // namespace

TEST_CASE("Phase 7B.5 video ABI layout and bounds", "[video][abi]") {
    CHECK(static_cast<uint32_t>(QIV_DEV_VIDEO) == 9u);
    CHECK(QIV_VIDEO_MAGIC == 0x51564944u);
    CHECK(QIV_VIDEO_VERSION == 1u);
    CHECK(sizeof(QivVideoCaps) == 64u);
    CHECK(sizeof(QivVideoControlPage) == 4096u);
    CHECK(sizeof(QivVideoReq) == 128u);
    CHECK(sizeof(QivVideoRsp) == 64u);
    CHECK(QIV_VIDEO_RING_TOTAL_SIZE == 0x30000u);
    CHECK(QIV_VIDEO_MAX_SG_PAGES == 4096u);
    CHECK(QIV_VIDEO_MAX_SESSIONS == 16u);
    CHECK(QIV_VIDEO_SG_SLOT_COUNT == 4u);
}

TEST_CASE("Phase 7B.5 validate_create_req accepts valid codecs and rejects invalid dims/masks", "[video][abi]") {
    constexpr uint32_t kAllMask =
        QIV_VIDEO_CODEC_AVC_DEC | QIV_VIDEO_CODEC_HEVC_DEC | QIV_VIDEO_CODEC_VP9_DEC |
        QIV_VIDEO_CODEC_AV1_DEC | QIV_VIDEO_CODEC_AVC_ENC | QIV_VIDEO_CODEC_HEVC_ENC;

    for (uint32_t cid = 0u; cid < QIV_VIDEO_CODEC_COUNT; ++cid) {
        const auto req = make_valid_create_req(cid, 1920u, 1080u);
        CHECK(qiv::video::validate_create_req(req, kAllMask) == QIV_VIDEO_STATUS_OK);
    }

    // Unsupported codec in host mask must fail closed.
    {
        const auto req = make_valid_create_req(QIV_VIDEO_CODEC_ID_AV1_DEC, 1920u, 1080u);
        CHECK(qiv::video::validate_create_req(req, QIV_VIDEO_CODEC_AVC_DEC) == QIV_VIDEO_STATUS_ENODEV);
    }

    // Unknown codec ID.
    {
        const auto req = make_valid_create_req(99u, 1920u, 1080u);
        CHECK(qiv::video::validate_create_req(req, kAllMask) == QIV_VIDEO_STATUS_EINVAL);
    }

    // Odd / zero / oversized dimensions.
    CHECK(qiv::video::validate_create_req(make_valid_create_req(QIV_VIDEO_CODEC_ID_AVC_DEC, 0u, 1080u), kAllMask) ==
          QIV_VIDEO_STATUS_EINVAL);
    CHECK(qiv::video::validate_create_req(make_valid_create_req(QIV_VIDEO_CODEC_ID_AVC_DEC, 1921u, 1080u), kAllMask) ==
          QIV_VIDEO_STATUS_EINVAL);
    CHECK(qiv::video::validate_create_req(make_valid_create_req(QIV_VIDEO_CODEC_ID_AVC_DEC, 14u, 16u), kAllMask) ==
          QIV_VIDEO_STATUS_EINVAL);
    CHECK(qiv::video::validate_create_req(make_valid_create_req(QIV_VIDEO_CODEC_ID_AVC_DEC, 4098u, 2160u), kAllMask) ==
          QIV_VIDEO_STATUS_EINVAL);
    CHECK(qiv::video::validate_create_req(make_valid_create_req(QIV_VIDEO_CODEC_ID_AVC_DEC, 4096u, 2162u), kAllMask) ==
          QIV_VIDEO_STATUS_EINVAL);
    CHECK(qiv::video::validate_create_req(make_valid_create_req(QIV_VIDEO_CODEC_ID_AVC_DEC, 4096u, 2160u), kAllMask) ==
          QIV_VIDEO_STATUS_OK);
}

TEST_CASE("Phase 7B.5 validate_submit_req and validate_sg_page_list reject hostile inputs", "[video][abi]") {
    const auto good = make_valid_decode_surface_req(1u, 65536u);
    CHECK(qiv::video::validate_submit_req(good) == QIV_VIDEO_STATUS_OK);

    // Oversized compressed bitstream (> 4 MiB).
    {
        auto req = make_valid_decode_surface_req(1u, QIV_VIDEO_MAX_COMPRESSED_BYTES + 1u);
        CHECK(qiv::video::validate_submit_req(req) == QIV_VIDEO_STATUS_EINVAL);
    }

    // Oversized CPU YUV buffer (> 16 MiB).
    {
        auto req = make_valid_decode_surface_req(1u, 4096u);
        req.flags = QIV_VIDEO_FLAG_CPU_YUV_OUT;
        req.color_buffer_id = 0u;
        std::memset(req.cb_token, 0, sizeof(req.cb_token));
        req.out_capacity_bytes = QIV_VIDEO_MAX_RAW_YUV_BYTES + 4096u;
        req.sg_page_count = (req.out_capacity_bytes + 4095u) / 4096u;
        CHECK(qiv::video::validate_submit_req(req) == QIV_VIDEO_STATUS_EINVAL);
    }

    // Out-of-range SG slot.
    {
        auto req = make_valid_decode_surface_req(1u, 4096u);
        req.sg_slot = QIV_VIDEO_SG_SLOT_COUNT;
        CHECK(qiv::video::validate_submit_req(req) == QIV_VIDEO_STATUS_EINVAL);
    }

    // Page count mismatch.
    {
        auto req = make_valid_decode_surface_req(1u, 8192u);
        req.sg_page_count = 1u;
        CHECK(qiv::video::validate_submit_req(req) == QIV_VIDEO_STATUS_EINVAL);
    }

    // Zero cb_token with non-zero color_buffer_id must fail closed.
    {
        auto req = make_valid_decode_surface_req(1u, 4096u);
        std::memset(req.cb_token, 0, sizeof(req.cb_token));
        CHECK(qiv::video::validate_submit_req(req) == QIV_VIDEO_STATUS_EACCES);
    }

    // SG page list validation: aligned RAM GPAs pass; unaligned / zero / MMIO hole fail.
    {
        const std::array<uint64_t, 2> good_pages = {0x02000000ULL, 0x02001000ULL};
        CHECK(qiv::video::validate_sg_page_list(good_pages, 8192u) == QIV_VIDEO_STATUS_OK);

        const std::array<uint64_t, 1> unaligned = {0x02000001ULL};
        CHECK(qiv::video::validate_sg_page_list(unaligned, 4096u) == QIV_VIDEO_STATUS_EINVAL);

        const std::array<uint64_t, 1> zero_gpa = {0ULL};
        CHECK(qiv::video::validate_sg_page_list(zero_gpa, 4096u) == QIV_VIDEO_STATUS_EINVAL);

        const std::array<uint64_t, 1> mmio_hole = {QIV_GPA_LOW_RAM_LIMIT};
        CHECK(qiv::video::validate_sg_page_list(mmio_hole, 4096u) == QIV_VIDEO_STATUS_EINVAL);

        const std::array<uint64_t, 1> high_ram = {QIV_GPA_HIGH_RAM_BASE + 0x10000ULL};
        CHECK(qiv::video::validate_sg_page_list(high_ram, 4096u) == QIV_VIDEO_STATUS_OK);
    }

    // NV12 size computation with overflow safety.
    CHECK(qiv::video::compute_nv12_size(1920u, 1080u) == 3110400u);
    CHECK(qiv::video::compute_nv12_size(4096u, 2160u) == 13271040u);
    CHECK(qiv::video::compute_nv12_size(0u, 1080u) == 0u);
    CHECK(qiv::video::compute_nv12_size(1921u, 1080u) == 0u);
    CHECK(qiv::video::compute_nv12_size(8192u, 8192u) == 0u);
}

TEST_CASE("Phase 7B.5 VideoSessionQuota isolates per-app-UID decoders, encoders and global cap", "[video][abi]") {
    qiv::video::VideoSessionQuota quota;

    // Trusted system caller (mediacodec uid=1046) charges on_behalf_uid=10123.
    for (uint32_t i = 0u; i < QIV_VIDEO_MAX_APP_DEC_SESSIONS; ++i) {
        CHECK(quota.try_acquire(1046u, 10123u, false));
    }
    // 5th decoder for app 10123 denied, while app 10124 still succeeds.
    CHECK_FALSE(quota.try_acquire(1046u, 10123u, false));
    CHECK(quota.try_acquire(1046u, 10124u, false));

    // App 10123 can still open up to 2 encoders independently of decoders.
    CHECK(quota.try_acquire(1046u, 10123u, true));
    CHECK(quota.try_acquire(1046u, 10123u, true));
    CHECK_FALSE(quota.try_acquire(1046u, 10123u, true));

    // Non-system caller (uid=10123) attempting to spoof on_behalf_uid=10999 is still charged to 10123.
    CHECK_FALSE(quota.try_acquire(10123u, 10999u, false));
    CHECK(quota.uid_decoders(10999u) == 0u);

    // Releasing one decoder for 10123 allows acquiring one again.
    quota.release(1046u, 10123u, false);
    CHECK(quota.try_acquire(1046u, 10123u, false));

    // Global cap (16) enforcement across distinct app UIDs.
    uint32_t acquired_extra = 0u;
    for (uint32_t uid = 10200u; uid < 10230u; ++uid) {
        if (quota.try_acquire(1046u, uid, false)) {
            ++acquired_extra;
        }
    }
    CHECK(quota.total_sessions() == QIV_VIDEO_MAX_SESSIONS);
    CHECK(acquired_extra == QIV_VIDEO_MAX_SESSIONS - 7u);
}

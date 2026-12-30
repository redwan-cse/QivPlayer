// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include "qiv_c2_catalog.hpp"
#include "qiv_video_client.hpp"

#include <C2Config.h>
#include <SimpleC2Component.h>
#include <SimpleC2Interface.h>

#include <cstdint>
#include <memory>
#include <vector>

namespace qiv::codec2 {

// Paravirtualized hardware video encoder (c2.qiv.{avc,hevc}.encoder).
// Accepts zero-readback GPU InputSurface Gralloc ColorBuffers as well as CPU YUV420
// ByteBuffer frames, outputting Annex-B bitstreams with C2StreamInitDataInfo CSD and
// SYNC keyframe markers.
class QivC2Encoder final : public android::SimpleC2Component {
public:
    class IntfImpl;

    static std::shared_ptr<C2ComponentInterface> create_interface(
        const QivC2CodecDescriptor& desc,
        c2_node_id_t id,
        const std::shared_ptr<C2ReflectorHelper>& helper);

    QivC2Encoder(
        const QivC2CodecDescriptor& desc,
        c2_node_id_t id,
        uint32_t client_uid,
        const std::shared_ptr<C2ReflectorHelper>& helper);

    QivC2Encoder(
        const QivC2CodecDescriptor& desc,
        c2_node_id_t id,
        uint32_t client_uid,
        const std::shared_ptr<IntfImpl>& intf_impl);

    ~QivC2Encoder() override;

    c2_status_t onInit() override;
    c2_status_t onStop() override;
    void onReset() override;
    void onRelease() override;
    c2_status_t onFlush_sm() override;

    void process(
        const std::unique_ptr<C2Work>& work,
        const std::shared_ptr<C2BlockPool>& pool) override;

    c2_status_t drain(
        uint32_t drain_mode,
        const std::shared_ptr<C2BlockPool>& pool) override;

private:
    bool ensure_session_locked();
    void destroy_session_locked() noexcept;

    bool pack_graphic_view_to_nv12(
        const C2GraphicView& view,
        uint32_t width,
        uint32_t height,
        std::vector<uint8_t>& out_nv12) const;

    struct DrainedPacket {
        std::vector<uint8_t> bytes;
        uint64_t pts_us = 0ULL;
        uint32_t out_flags = 0u;
    };

    bool emit_encoded_output(
        const QivVideoSubmitIoctl& rsp,
        const std::shared_ptr<C2BlockPool>& pool,
        const std::unique_ptr<C2Work>& work,
        bool is_eos);

    bool emit_encoded_span(
        std::span<const uint8_t> bitstream,
        uint64_t out_pts_us,
        uint32_t out_flags,
        const std::shared_ptr<C2BlockPool>& pool,
        const std::unique_ptr<C2Work>& work,
        bool is_eos);

    void drain_and_emit_eos(
        std::vector<DrainedPacket>& packets,
        const std::shared_ptr<C2BlockPool>& pool,
        const std::unique_ptr<C2Work>& work);

    QivC2CodecDescriptor desc_{};
    uint32_t client_uid_ = 0u;
    std::shared_ptr<IntfImpl> intf_;
    std::unique_ptr<QivVideoClient> client_;
    uint32_t session_id_ = 0u;
    uint32_t width_ = 1280u;
    uint32_t height_ = 720u;
    uint32_t last_bitrate_bps_ = 0u;
    bool csd_sent_ = false;
    bool signalled_error_ = false;
    std::vector<uint8_t> in_nv12_scratch_;
    std::vector<uint8_t> out_bitstream_scratch_;
};

} // namespace qiv::codec2

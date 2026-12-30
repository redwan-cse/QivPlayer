// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include "qiv_c2_catalog.hpp"
#include "qiv_video_client.hpp"

#include <C2Config.h>
#include <SimpleC2Component.h>
#include <SimpleC2Interface.h>

#include <cstdint>
#include <deque>
#include <memory>
#include <vector>

namespace qiv::codec2 {

// Paravirtualized hardware video decoder (c2.qiv.{avc,hevc,vp9,av1}.decoder).
// Decodes directly into host D3D11 ColorBuffers in Surface mode (zero guest shadow RAM,
// zero CPU readback) and transparently supports CPU NV12 ByteBuffer/ImageReader mode.
class QivC2Decoder final : public android::SimpleC2Component {
public:
    class IntfImpl;

    static std::shared_ptr<C2ComponentInterface> create_interface(
        const QivC2CodecDescriptor& desc,
        c2_node_id_t id,
        const std::shared_ptr<C2ReflectorHelper>& helper);

    QivC2Decoder(
        const QivC2CodecDescriptor& desc,
        c2_node_id_t id,
        uint32_t client_uid,
        const std::shared_ptr<C2ReflectorHelper>& helper);

    QivC2Decoder(
        const QivC2CodecDescriptor& desc,
        c2_node_id_t id,
        uint32_t client_uid,
        const std::shared_ptr<IntfImpl>& intf_impl);

    ~QivC2Decoder() override;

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
    struct PendingFrame {
        uint64_t frame_index = 0ULL;
        uint64_t timestamp_us = 0ULL;
    };

    bool ensure_session_locked();
    void destroy_session_locked() noexcept;

    bool submit_one_output(
        const QivVideoSubmitIoctl& rsp,
        const std::shared_ptr<C2GraphicBlock>& block,
        bool cpu_yuv_mode,
        const std::unique_ptr<C2Work>& current_work,
        bool is_eos);

    bool copy_nv12_to_graphic_block(
        const uint8_t* nv12_data,
        size_t nv12_bytes,
        uint32_t coded_w,
        uint32_t coded_h,
        const std::shared_ptr<C2GraphicBlock>& block) const noexcept;

    void drain_remaining(
        const std::shared_ptr<C2BlockPool>& pool,
        const std::unique_ptr<C2Work>* eos_work);

    QivC2CodecDescriptor desc_{};
    uint32_t client_uid_ = 0u;
    std::shared_ptr<IntfImpl> intf_;
    std::unique_ptr<QivVideoClient> client_;
    uint32_t session_id_ = 0u;
    uint32_t width_ = 320u;
    uint32_t height_ = 240u;
    uint32_t coded_width_ = 320u;
    uint32_t coded_height_ = 240u;
    C2Rect crop_{320u, 240u};
    std::vector<uint8_t> nv12_scratch_;
    std::deque<PendingFrame> pending_frames_;
    bool signalled_error_ = false;
};

} // namespace qiv::codec2

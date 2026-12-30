// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#define LOG_TAG "QivC2Encoder"

#include "QivC2Encoder.hpp"

#include "../gralloc/qiv_yuv_convert.h"

#include <C2AllocatorGralloc.h>
#include <C2PlatformSupport.h>
#include <android-C2Buffer.h>
#include <cutils/native_handle.h>
#include <log/log.h>
#include <media/stagefright/foundation/MediaDefs.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace qiv::codec2 {

namespace {

constexpr uint32_t kDefaultBitrateBps = 4'000'000u;
constexpr uint32_t kMinBitrateBps = 64'000u;
constexpr uint32_t kMaxBitrateBps = 50'000'000u;
constexpr float kDefaultFps = 30.0f;
constexpr uint32_t kMaxDrainIterations = 16u;

using NativeHandlePtr = std::unique_ptr<native_handle_t, decltype(&native_handle_delete)>;

uint32_t pack_color_aspect(const C2ColorAspectsStruct& ca) noexcept {
    uint32_t out = QIV_VIDEO_COLOR_BT709;
    if (ca.matrix == C2Color::MATRIX_BT601) {
        out = QIV_VIDEO_COLOR_BT601;
    } else if (ca.matrix == C2Color::MATRIX_BT2020 || ca.matrix == C2Color::MATRIX_BT2020_CONSTANT) {
        out = QIV_VIDEO_COLOR_BT2020;
    }
    if (ca.range == C2Color::RANGE_FULL) {
        out |= QIV_VIDEO_COLOR_FULL_RANGE;
    }
    return out;
}

} // namespace

class QivC2Encoder::IntfImpl final : public android::SimpleInterface<void>::BaseParams {
public:
    IntfImpl(
        const QivC2CodecDescriptor& desc,
        const std::shared_ptr<C2ReflectorHelper>& helper)
        : android::SimpleInterface<void>::BaseParams(
              helper,
              desc.name,
              C2Component::KIND_ENCODER,
              C2Component::DOMAIN_VIDEO,
              desc.media_type) {
        noPrivateBuffers();
        noInputReferences();
        noOutputReferences();
        noTimeStretch();
        setDerivedInstance(this);

        const uint64_t default_in_usage =
            android::C2AndroidMemoryUsage::FromGrallocUsage(QIV_GRALLOC_USAGE_VIDEO_ENCODER).expected;
        addParameter(
            DefineParam(mUsage, C2_PARAMKEY_INPUT_STREAM_USAGE)
                .withDefault(new C2StreamUsageTuning::input(0u, default_in_usage))
                .withFields({C2F(mUsage, value).any()})
                .withSetter(UsageSetter)
                .build());

        addParameter(
            DefineParam(mAttrib, C2_PARAMKEY_COMPONENT_ATTRIBUTES)
                .withConstValue(new C2ComponentAttributesSetting(C2Component::ATTRIB_IS_TEMPORAL))
                .build());

        addParameter(
            DefineParam(mSize, C2_PARAMKEY_PICTURE_SIZE)
                .withDefault(new C2StreamPictureSizeInfo::input(0u, 1280u, 720u))
                .withFields({
                    C2F(mSize, width).inRange(QIV_VIDEO_MIN_DIM, QIV_VIDEO_MAX_WIDTH, 2u),
                    C2F(mSize, height).inRange(QIV_VIDEO_MIN_DIM, QIV_VIDEO_MAX_HEIGHT, 2u),
                })
                .withSetter(SizeSetter)
                .build());

        addParameter(
            DefineParam(mFrameRate, C2_PARAMKEY_FRAME_RATE)
                .withDefault(new C2StreamFrameRateInfo::output(0u, kDefaultFps))
                .withFields({C2F(mFrameRate, value).greaterThan(0.0f)})
                .withSetter(android::Setter<decltype(*mFrameRate)>::StrictValueWithNoDeps)
                .build());

        addParameter(
            DefineParam(mBitrateMode, C2_PARAMKEY_BITRATE_MODE)
                .withDefault(new C2StreamBitrateModeTuning::output(0u, C2Config::BITRATE_VARIABLE))
                .withFields({
                    C2F(mBitrateMode, value).oneOf({
                        C2Config::BITRATE_CONST,
                        C2Config::BITRATE_VARIABLE,
                        C2Config::BITRATE_IGNORE,
                    }),
                })
                .withSetter(android::Setter<decltype(*mBitrateMode)>::StrictValueWithNoDeps)
                .build());

        addParameter(
            DefineParam(mBitrate, C2_PARAMKEY_BITRATE)
                .withDefault(new C2StreamBitrateInfo::output(0u, kDefaultBitrateBps))
                .withFields({C2F(mBitrate, value).inRange(kMinBitrateBps, kMaxBitrateBps)})
                .withSetter(BitrateSetter)
                .build());

        addParameter(
            DefineParam(mIntraRefresh, C2_PARAMKEY_INTRA_REFRESH)
                .withDefault(new C2StreamIntraRefreshTuning::output(
                    0u, C2Config::INTRA_REFRESH_DISABLED, 0.0f))
                .withFields({
                    C2F(mIntraRefresh, mode).oneOf({
                        C2Config::INTRA_REFRESH_DISABLED,
                        C2Config::INTRA_REFRESH_ARBITRARY,
                    }),
                    C2F(mIntraRefresh, period).any(),
                })
                .withSetter(IntraRefreshSetter)
                .build());

        configure_profile_level(desc.codec_id);

        addParameter(
            DefineParam(mRequestSync, C2_PARAMKEY_REQUEST_SYNC_FRAME)
                .withDefault(new C2StreamRequestSyncFrameTuning::output(0u, C2_FALSE))
                .withFields({C2F(mRequestSync, value).oneOf({C2_FALSE, C2_TRUE})})
                .withSetter(android::Setter<decltype(*mRequestSync)>::NonStrictValueWithNoDeps)
                .build());

        addParameter(
            DefineParam(mSyncFramePeriod, C2_PARAMKEY_SYNC_FRAME_INTERVAL)
                .withDefault(new C2StreamSyncFrameIntervalTuning::output(0u, 1'000'000))
                .withFields({C2F(mSyncFramePeriod, value).any()})
                .withSetter(android::Setter<decltype(*mSyncFramePeriod)>::StrictValueWithNoDeps)
                .build());

        addParameter(
            DefineParam(mColorAspects, C2_PARAMKEY_COLOR_ASPECTS)
                .withDefault(new C2StreamColorAspectsInfo::input(
                    0u, C2Color::RANGE_UNSPECIFIED, C2Color::PRIMARIES_UNSPECIFIED,
                    C2Color::TRANSFER_UNSPECIFIED, C2Color::MATRIX_UNSPECIFIED))
                .withFields({
                    C2F(mColorAspects, range).inRange(
                        C2Color::RANGE_UNSPECIFIED, C2Color::RANGE_OTHER),
                    C2F(mColorAspects, primaries).inRange(
                        C2Color::PRIMARIES_UNSPECIFIED, C2Color::PRIMARIES_OTHER),
                    C2F(mColorAspects, transfer).inRange(
                        C2Color::TRANSFER_UNSPECIFIED, C2Color::TRANSFER_OTHER),
                    C2F(mColorAspects, matrix).inRange(
                        C2Color::MATRIX_UNSPECIFIED, C2Color::MATRIX_OTHER),
                })
                .withSetter(ColorAspectsSetter)
                .build());

        addParameter(
            DefineParam(mCodedColorAspects, C2_PARAMKEY_VUI_COLOR_ASPECTS)
                .withDefault(new C2StreamColorAspectsInfo::output(
                    0u, C2Color::RANGE_LIMITED, C2Color::PRIMARIES_UNSPECIFIED,
                    C2Color::TRANSFER_UNSPECIFIED, C2Color::MATRIX_UNSPECIFIED))
                .withFields({
                    C2F(mCodedColorAspects, range).inRange(
                        C2Color::RANGE_UNSPECIFIED, C2Color::RANGE_OTHER),
                    C2F(mCodedColorAspects, primaries).inRange(
                        C2Color::PRIMARIES_UNSPECIFIED, C2Color::PRIMARIES_OTHER),
                    C2F(mCodedColorAspects, transfer).inRange(
                        C2Color::TRANSFER_UNSPECIFIED, C2Color::TRANSFER_OTHER),
                    C2F(mCodedColorAspects, matrix).inRange(
                        C2Color::MATRIX_UNSPECIFIED, C2Color::MATRIX_OTHER),
                })
                .withSetter(CodedColorAspectsSetter, mColorAspects)
                .build());
    }

    uint32_t getWidth() {
        auto locked = lock();
        return mSize->width;
    }

    uint32_t getHeight() {
        auto locked = lock();
        return mSize->height;
    }

    uint32_t getBitrate() {
        auto locked = lock();
        return mBitrate->value;
    }

    uint32_t getFps() {
        auto locked = lock();
        const float fps = std::isfinite(mFrameRate->value) ? mFrameRate->value : kDefaultFps;
        return static_cast<uint32_t>(std::clamp(std::lround(fps), 1L, 240L));
    }

    uint32_t getIntraPeriodFrames() {
        auto locked = lock();
        const float fps = std::isfinite(mFrameRate->value) ? std::clamp(mFrameRate->value, 1.0f, 240.0f) : kDefaultFps;
        const int64_t period_us = mSyncFramePeriod->value;
        if (period_us <= 0) {
            return 1u;
        }
        const double frames = (static_cast<double>(period_us) / 1'000'000.0) * static_cast<double>(fps);
        return static_cast<uint32_t>(std::clamp(std::llround(frames), 1LL, 600LL));
    }

    bool consumeRequestSyncFrame() {
        auto locked = lock();
        if (mRequestSync->value == C2_TRUE) {
            mRequestSync->value = C2_FALSE;
            return true;
        }
        return false;
    }

    uint32_t getColorAspectPacked() {
        auto locked = lock();
        return pack_color_aspect(*mCodedColorAspects);
    }

private:
    void configure_profile_level(uint32_t codec_id) {
        if (codec_id == QIV_VIDEO_CODEC_ID_HEVC_ENC) {
            addParameter(
                DefineParam(mProfileLevel, C2_PARAMKEY_PROFILE_LEVEL)
                    .withDefault(new C2StreamProfileLevelInfo::output(
                        0u, C2Config::PROFILE_HEVC_MAIN, C2Config::LEVEL_HEVC_MAIN_5_1))
                    .withFields({
                        C2F(mProfileLevel, profile).oneOf({
                            C2Config::PROFILE_HEVC_MAIN,
                            C2Config::PROFILE_HEVC_MAIN_STILL,
                        }),
                        C2F(mProfileLevel, level).oneOf({
                            C2Config::LEVEL_HEVC_MAIN_1,
                            C2Config::LEVEL_HEVC_MAIN_2, C2Config::LEVEL_HEVC_MAIN_2_1,
                            C2Config::LEVEL_HEVC_MAIN_3, C2Config::LEVEL_HEVC_MAIN_3_1,
                            C2Config::LEVEL_HEVC_MAIN_4, C2Config::LEVEL_HEVC_MAIN_4_1,
                            C2Config::LEVEL_HEVC_MAIN_5, C2Config::LEVEL_HEVC_MAIN_5_1,
                            C2Config::LEVEL_HEVC_MAIN_5_2,
                        }),
                    })
                    .withSetter(ProfileLevelSetter)
                    .build());
        } else {
            addParameter(
                DefineParam(mProfileLevel, C2_PARAMKEY_PROFILE_LEVEL)
                    .withDefault(new C2StreamProfileLevelInfo::output(
                        0u, C2Config::PROFILE_AVC_BASELINE, C2Config::LEVEL_AVC_4_1))
                    .withFields({
                        C2F(mProfileLevel, profile).oneOf({
                            C2Config::PROFILE_AVC_BASELINE,
                            C2Config::PROFILE_AVC_CONSTRAINED_BASELINE,
                            C2Config::PROFILE_AVC_MAIN,
                            C2Config::PROFILE_AVC_HIGH,
                        }),
                        C2F(mProfileLevel, level).oneOf({
                            C2Config::LEVEL_AVC_1, C2Config::LEVEL_AVC_1B,
                            C2Config::LEVEL_AVC_1_1, C2Config::LEVEL_AVC_1_2,
                            C2Config::LEVEL_AVC_1_3, C2Config::LEVEL_AVC_2,
                            C2Config::LEVEL_AVC_2_1, C2Config::LEVEL_AVC_2_2,
                            C2Config::LEVEL_AVC_3, C2Config::LEVEL_AVC_3_1,
                            C2Config::LEVEL_AVC_3_2, C2Config::LEVEL_AVC_4,
                            C2Config::LEVEL_AVC_4_1, C2Config::LEVEL_AVC_4_2,
                            C2Config::LEVEL_AVC_5, C2Config::LEVEL_AVC_5_1,
                            C2Config::LEVEL_AVC_5_2,
                        }),
                    })
                    .withSetter(ProfileLevelSetter)
                    .build());
        }
    }

    static C2R UsageSetter(bool /*mayBlock*/, C2P<C2StreamUsageTuning::input>& /*me*/) {
        return C2R::Ok();
    }

    static C2R SizeSetter(
        bool /*mayBlock*/,
        const C2P<C2StreamPictureSizeInfo::input>& old_me,
        C2P<C2StreamPictureSizeInfo::input>& me) {
        C2R res = C2R::Ok();
        if (!me.F(me.v.width).supportsAtAll(me.v.width)) {
            res = res.plus(C2SettingResultBuilder::BadValue(me.F(me.v.width)));
            me.set().width = old_me.v.width;
        }
        if (!me.F(me.v.height).supportsAtAll(me.v.height)) {
            res = res.plus(C2SettingResultBuilder::BadValue(me.F(me.v.height)));
            me.set().height = old_me.v.height;
        }
        return res;
    }

    static C2R BitrateSetter(bool /*mayBlock*/, C2P<C2StreamBitrateInfo::output>& me) {
        me.set().value = std::clamp(me.v.value, kMinBitrateBps, kMaxBitrateBps);
        return C2R::Ok();
    }

    static C2R IntraRefreshSetter(bool /*mayBlock*/, C2P<C2StreamIntraRefreshTuning::output>& me) {
        if (me.v.period < 1.0f) {
            me.set().mode = C2Config::INTRA_REFRESH_DISABLED;
            me.set().period = 0.0f;
        }
        return C2R::Ok();
    }

    static C2R ProfileLevelSetter(bool /*mayBlock*/, C2P<C2StreamProfileLevelInfo::output>& /*me*/) {
        return C2R::Ok();
    }

    static C2R ColorAspectsSetter(bool /*mayBlock*/, C2P<C2StreamColorAspectsInfo::input>& me) {
        if (me.v.range > C2Color::RANGE_OTHER) {
            me.set().range = C2Color::RANGE_OTHER;
        }
        if (me.v.primaries > C2Color::PRIMARIES_OTHER) {
            me.set().primaries = C2Color::PRIMARIES_OTHER;
        }
        if (me.v.transfer > C2Color::TRANSFER_OTHER) {
            me.set().transfer = C2Color::TRANSFER_OTHER;
        }
        if (me.v.matrix > C2Color::MATRIX_OTHER) {
            me.set().matrix = C2Color::MATRIX_OTHER;
        }
        return C2R::Ok();
    }

    static C2R CodedColorAspectsSetter(
        bool /*mayBlock*/,
        C2P<C2StreamColorAspectsInfo::output>& me,
        const C2P<C2StreamColorAspectsInfo::input>& coded) {
        me.set().range = coded.v.range;
        me.set().primaries = coded.v.primaries;
        me.set().transfer = coded.v.transfer;
        me.set().matrix = coded.v.matrix;
        return C2R::Ok();
    }

    std::shared_ptr<C2StreamUsageTuning::input> mUsage;
    std::shared_ptr<C2StreamPictureSizeInfo::input> mSize;
    std::shared_ptr<C2StreamFrameRateInfo::output> mFrameRate;
    std::shared_ptr<C2StreamBitrateModeTuning::output> mBitrateMode;
    std::shared_ptr<C2StreamBitrateInfo::output> mBitrate;
    std::shared_ptr<C2StreamIntraRefreshTuning::output> mIntraRefresh;
    std::shared_ptr<C2StreamProfileLevelInfo::output> mProfileLevel;
    std::shared_ptr<C2StreamRequestSyncFrameTuning::output> mRequestSync;
    std::shared_ptr<C2StreamSyncFrameIntervalTuning::output> mSyncFramePeriod;
    std::shared_ptr<C2StreamColorAspectsInfo::input> mColorAspects;
    std::shared_ptr<C2StreamColorAspectsInfo::output> mCodedColorAspects;
};

std::shared_ptr<C2ComponentInterface> QivC2Encoder::create_interface(
    const QivC2CodecDescriptor& desc,
    c2_node_id_t id,
    const std::shared_ptr<C2ReflectorHelper>& helper) {
    return std::make_shared<android::SimpleInterface<IntfImpl>>(
        desc.name, id, std::make_shared<IntfImpl>(desc, helper));
}

QivC2Encoder::QivC2Encoder(
    const QivC2CodecDescriptor& desc,
    c2_node_id_t id,
    uint32_t client_uid,
    const std::shared_ptr<C2ReflectorHelper>& helper)
    : QivC2Encoder(desc, id, client_uid, std::make_shared<IntfImpl>(desc, helper)) {}

QivC2Encoder::QivC2Encoder(
    const QivC2CodecDescriptor& desc,
    c2_node_id_t id,
    uint32_t client_uid,
    const std::shared_ptr<IntfImpl>& intf_impl)
    : android::SimpleC2Component(
          std::make_shared<android::SimpleInterface<IntfImpl>>(desc.name, id, intf_impl)),
      desc_(desc),
      client_uid_(client_uid),
      intf_(intf_impl) {}

QivC2Encoder::~QivC2Encoder() {
    onRelease();
}

c2_status_t QivC2Encoder::onInit() {
    signalled_error_ = false;
    csd_sent_ = false;
    if (!client_) {
        client_ = QivVideoClient::open_default();
        if (!client_) {
            return C2_CORRUPTED;
        }
    }
    return C2_OK;
}

c2_status_t QivC2Encoder::onStop() {
    destroy_session_locked();
    csd_sent_ = false;
    signalled_error_ = false;
    return C2_OK;
}

void QivC2Encoder::onReset() {
    destroy_session_locked();
    csd_sent_ = false;
    in_nv12_scratch_.clear();
    out_bitstream_scratch_.clear();
    signalled_error_ = false;
}

void QivC2Encoder::onRelease() {
    destroy_session_locked();
    csd_sent_ = false;
    in_nv12_scratch_.clear();
    out_bitstream_scratch_.clear();
    client_.reset();
    signalled_error_ = false;
}

c2_status_t QivC2Encoder::onFlush_sm() {
    if (client_ && session_id_ != 0u) {
        QivVideoSubmitIoctl io{};
        io.opcode = QIV_VIDEO_OP_FLUSH;
        io.session_id = session_id_;
        (void)client_->flush(io);
    }
    return C2_OK;
}

bool QivC2Encoder::ensure_session_locked() {
    if (session_id_ != 0u) {
        return true;
    }
    if (!client_) {
        client_ = QivVideoClient::open_default();
        if (!client_) {
            return false;
        }
    }
    width_ = std::clamp(intf_->getWidth(), QIV_VIDEO_MIN_DIM, QIV_VIDEO_MAX_WIDTH);
    height_ = std::clamp(intf_->getHeight(), QIV_VIDEO_MIN_DIM, QIV_VIDEO_MAX_HEIGHT);
    last_bitrate_bps_ = intf_->getBitrate();

    QivVideoCreateSessionIoctl io{};
    io.codec_id = desc_.codec_id;
    io.width = width_;
    io.height = height_;
    io.bitrate_bps = last_bitrate_bps_;
    io.fps = intf_->getFps();
    io.intra_period = intf_->getIntraPeriodFrames();
    io.on_behalf_uid = client_uid_;
    io.color_aspect = intf_->getColorAspectPacked();
    if (!client_->create_session(io) || io.status != QIV_VIDEO_STATUS_OK || io.session_id == 0u) {
        ALOGE("QivC2Encoder(%s): create_session(%ux%u, bps=%u, fps=%u, uid=%u) failed status=%d",
              desc_.name, width_, height_, io.bitrate_bps, io.fps, client_uid_, io.status);
        return false;
    }
    session_id_ = io.session_id;
    if (out_bitstream_scratch_.size() < QIV_VIDEO_MAX_COMPRESSED_BYTES) {
        out_bitstream_scratch_.resize(QIV_VIDEO_MAX_COMPRESSED_BYTES);
    }
    return true;
}

void QivC2Encoder::destroy_session_locked() noexcept {
    if (client_ && session_id_ != 0u) {
        (void)client_->destroy_session(session_id_);
    }
    session_id_ = 0u;
}

bool QivC2Encoder::pack_graphic_view_to_nv12(
    const C2GraphicView& view,
    uint32_t width,
    uint32_t height,
    std::vector<uint8_t>& out_nv12) const {
    if (view.error() != C2_OK || width == 0u || height == 0u) {
        return false;
    }
    const C2PlanarLayout layout = view.layout();
    if (layout.type != C2PlanarLayout::TYPE_YUV || layout.numPlanes < 3u) {
        return false;
    }

    const uint64_t y_size = static_cast<uint64_t>(width) * static_cast<uint64_t>(height);
    const uint64_t total = y_size + (y_size / 2ULL);
    if (total == 0ULL || total > QIV_VIDEO_MAX_RAW_YUV_BYTES) {
        return false;
    }
    out_nv12.resize(static_cast<size_t>(total));

    const uint8_t* src_y = view.data()[C2PlanarLayout::PLANE_Y];
    const uint8_t* src_u = view.data()[C2PlanarLayout::PLANE_U];
    const uint8_t* src_v = view.data()[C2PlanarLayout::PLANE_V];
    if (src_y == nullptr || src_u == nullptr || src_v == nullptr) {
        return false;
    }

    const int32_t y_row_inc = layout.planes[C2PlanarLayout::PLANE_Y].rowInc;
    const int32_t u_row_inc = layout.planes[C2PlanarLayout::PLANE_U].rowInc;
    const int32_t v_row_inc = layout.planes[C2PlanarLayout::PLANE_V].rowInc;
    const int32_t u_col_inc = layout.planes[C2PlanarLayout::PLANE_U].colInc;
    const int32_t v_col_inc = layout.planes[C2PlanarLayout::PLANE_V].colInc;
    if (y_row_inc <= 0 || u_row_inc <= 0 || v_row_inc <= 0 || u_col_inc <= 0 || v_col_inc <= 0) {
        return false;
    }

    const uint32_t copy_w = std::min(width, view.width());
    const uint32_t copy_h = std::min(height, view.height());
    std::memset(out_nv12.data(), 0, static_cast<size_t>(y_size));
    std::memset(out_nv12.data() + static_cast<size_t>(y_size), 128, static_cast<size_t>(y_size / 2ULL));

    for (uint32_t row = 0u; row < copy_h; ++row) {
        std::memcpy(out_nv12.data() + static_cast<size_t>(row) * static_cast<size_t>(width),
                    src_y + static_cast<size_t>(row) * static_cast<size_t>(y_row_inc),
                    copy_w);
    }

    uint8_t* dst_uv = out_nv12.data() + static_cast<size_t>(y_size);
    const uint32_t chroma_w = (copy_w + 1u) / 2u;
    const uint32_t chroma_h = (copy_h + 1u) / 2u;
    for (uint32_t row = 0u; row < chroma_h; ++row) {
        const uint8_t* su_row = src_u + static_cast<size_t>(row) * static_cast<size_t>(u_row_inc);
        const uint8_t* sv_row = src_v + static_cast<size_t>(row) * static_cast<size_t>(v_row_inc);
        uint8_t* duv_row = dst_uv + static_cast<size_t>(row) * static_cast<size_t>(width);
        for (uint32_t col = 0u; col < chroma_w; ++col) {
            duv_row[col * 2u] = su_row[static_cast<size_t>(col) * static_cast<size_t>(u_col_inc)];
            duv_row[col * 2u + 1u] = sv_row[static_cast<size_t>(col) * static_cast<size_t>(v_col_inc)];
        }
    }
    return true;
}

bool QivC2Encoder::emit_encoded_span(
    std::span<const uint8_t> bitstream,
    uint64_t out_pts_us,
    uint32_t out_flags,
    const std::shared_ptr<C2BlockPool>& pool,
    const std::unique_ptr<C2Work>& work,
    bool is_eos) {
    if (!pool || !work || bitstream.empty()) {
        return false;
    }

    if (!csd_sent_) {
        const bool is_hevc = (desc_.codec_id == QIV_VIDEO_CODEC_ID_HEVC_ENC);
        const auto csd_bytes = qiv_c2_extract_annexb_csd(bitstream, is_hevc);
        if (!csd_bytes.empty()) {
            std::unique_ptr<C2StreamInitDataInfo::output> csd =
                C2StreamInitDataInfo::output::AllocUnique(csd_bytes.size(), 0u);
            if (csd) {
                std::memcpy(csd->m.value, csd_bytes.data(), csd_bytes.size());
                work->worklets.front()->output.configUpdate.push_back(std::move(csd));
                csd_sent_ = true;
            }
        }
    }

    std::shared_ptr<C2LinearBlock> out_block;
    const C2MemoryUsage usage{C2MemoryUsage::CPU_READ, C2MemoryUsage::CPU_WRITE};
    const c2_status_t ferr = pool->fetchLinearBlock(bitstream.size(), usage, &out_block);
    if (ferr != C2_OK || !out_block) {
        work->result = ferr;
        work->workletsProcessed = 1u;
        return false;
    }

    C2WriteView w_view = out_block->map().get();
    if (w_view.error() != C2_OK || w_view.capacity() < bitstream.size()) {
        work->result = C2_CORRUPTED;
        work->workletsProcessed = 1u;
        return false;
    }
    std::memcpy(w_view.data(), bitstream.data(), bitstream.size());

    std::shared_ptr<C2Buffer> buffer = createLinearBuffer(out_block, 0u, bitstream.size());
    if ((out_flags & QIV_VIDEO_FLAG_KEYFRAME) != 0u) {
        buffer->setInfo(std::make_shared<C2StreamPictureTypeMaskInfo::output>(
            0u, C2Config::SYNC_FRAME));
    }

    work->worklets.front()->output.flags =
        is_eos ? C2FrameData::FLAG_END_OF_STREAM : static_cast<C2FrameData::flags_t>(0u);
    work->worklets.front()->output.buffers.clear();
    work->worklets.front()->output.buffers.push_back(std::move(buffer));
    work->worklets.front()->output.ordinal = work->input.ordinal;
    if (out_pts_us != 0ULL) {
        work->worklets.front()->output.ordinal.timestamp = out_pts_us;
    }
    work->workletsProcessed = 1u;
    work->result = C2_OK;
    return true;
}

bool QivC2Encoder::emit_encoded_output(
    const QivVideoSubmitIoctl& rsp,
    const std::shared_ptr<C2BlockPool>& pool,
    const std::unique_ptr<C2Work>& work,
    bool is_eos) {
    if (rsp.out_bytes == 0u || rsp.out_bytes > out_bitstream_scratch_.size()) {
        return false;
    }
    return emit_encoded_span(
        std::span<const uint8_t>(out_bitstream_scratch_.data(), rsp.out_bytes),
        rsp.out_pts_us, rsp.out_flags, pool, work, is_eos);
}

void QivC2Encoder::drain_and_emit_eos(
    std::vector<DrainedPacket>& packets,
    const std::shared_ptr<C2BlockPool>& pool,
    const std::unique_ptr<C2Work>& work) {
    if (client_ && session_id_ != 0u) {
        for (uint32_t i = 0u; i < kMaxDrainIterations; ++i) {
            QivVideoSubmitIoctl dio{};
            dio.opcode = QIV_VIDEO_OP_DRAIN;
            dio.session_id = session_id_;
            dio.out_user_ptr = static_cast<uint64_t>(
                reinterpret_cast<uintptr_t>(out_bitstream_scratch_.data()));
            dio.out_capacity_bytes = static_cast<uint32_t>(out_bitstream_scratch_.size());
            if (!client_->drain(dio) || dio.status != QIV_VIDEO_STATUS_OK ||
                (dio.out_flags & QIV_VIDEO_FLAG_OUTPUT_READY) == 0u ||
                dio.out_bytes == 0u || dio.out_bytes > out_bitstream_scratch_.size()) {
                break;
            }
            DrainedPacket pkt{};
            pkt.bytes.assign(out_bitstream_scratch_.begin(),
                             out_bitstream_scratch_.begin() + dio.out_bytes);
            pkt.pts_us = dio.out_pts_us;
            pkt.out_flags = dio.out_flags;
            packets.push_back(std::move(pkt));
        }
    }

    if (packets.empty()) {
        work->worklets.front()->output.flags = C2FrameData::FLAG_END_OF_STREAM;
        work->worklets.front()->output.buffers.clear();
        work->workletsProcessed = 1u;
        work->result = C2_OK;
        return;
    }

    const uint64_t frame_index = work->input.ordinal.frameIndex.peeku();
    for (size_t i = 0u; i + 1u < packets.size(); ++i) {
        const auto& pkt = packets[i];
        cloneAndSend(
            frame_index, work,
            [this, &pkt, &pool](const std::unique_ptr<C2Work>& cloned) {
                (void)emit_encoded_span(
                    pkt.bytes, pkt.pts_us, pkt.out_flags, pool, cloned, /*is_eos=*/false);
            });
    }
    const auto& last = packets.back();
    (void)emit_encoded_span(
        last.bytes, last.pts_us, last.out_flags, pool, work, /*is_eos=*/true);
}

void QivC2Encoder::process(
    const std::unique_ptr<C2Work>& work,
    const std::shared_ptr<C2BlockPool>& pool) {
    work->result = C2_OK;
    work->workletsProcessed = 0u;
    work->worklets.front()->output.flags = work->input.flags;
    work->worklets.front()->output.buffers.clear();
    work->worklets.front()->output.ordinal = work->input.ordinal;

    if (signalled_error_) {
        work->result = C2_BAD_VALUE;
        work->workletsProcessed = 1u;
        return;
    }

    const bool eos = (work->input.flags & C2FrameData::FLAG_END_OF_STREAM) != 0u;
    const bool has_graphic =
        !work->input.buffers.empty() && work->input.buffers[0] &&
        !work->input.buffers[0]->data().graphicBlocks().empty();

    if (!has_graphic) {
        if (eos) {
            std::vector<DrainedPacket> drained;
            drain_and_emit_eos(drained, pool, work);
            return;
        }
        work->worklets.front()->output.flags = static_cast<C2FrameData::flags_t>(0u);
        work->worklets.front()->output.buffers.clear();
        work->workletsProcessed = 1u;
        work->result = C2_OK;
        return;
    }

    if (!ensure_session_locked()) {
        signalled_error_ = true;
        work->result = C2_CORRUPTED;
        work->workletsProcessed = 1u;
        return;
    }

    const auto graphic_blocks = work->input.buffers[0]->data().graphicBlocks();
    const C2ConstGraphicBlock graphic = graphic_blocks.front();
    NativeHandlePtr nh(android::UnwrapNativeCodec2GrallocHandle(graphic.handle()),
                       &native_handle_delete);
    QivGrallocHandle qh{};
    const bool unpacked = nh && qiv_c2_unpack_gralloc_handle(
        nh->version, nh->numFds, nh->numInts, nh->data, qh);

    QivVideoSubmitIoctl io{};
    io.opcode = QIV_VIDEO_OP_SUBMIT_ENCODE;
    io.session_id = session_id_;
    io.width = width_;
    io.height = height_;
    io.pts_us = work->input.ordinal.timestamp.peeku();
    io.out_user_ptr = static_cast<uint64_t>(
        reinterpret_cast<uintptr_t>(out_bitstream_scratch_.data()));
    io.out_capacity_bytes = static_cast<uint32_t>(out_bitstream_scratch_.size());

    if (intf_->consumeRequestSyncFrame()) {
        io.flags |= QIV_VIDEO_FLAG_KEYFRAME;
    }
    const uint32_t cur_bitrate = intf_->getBitrate();
    if (cur_bitrate != last_bitrate_bps_) {
        QivVideoSubmitIoctl cfg_io{};
        cfg_io.opcode = QIV_VIDEO_OP_CONFIGURE;
        cfg_io.session_id = session_id_;
        cfg_io.bitrate_bps = cur_bitrate;
        (void)client_->submit(cfg_io);
        io.bitrate_bps = cur_bitrate;
        last_bitrate_bps_ = cur_bitrate;
    }
    if (eos) {
        io.flags |= QIV_VIDEO_FLAG_EOS;
    }

    // Use CPU NV12 ByteBuffer path only when input is a CPU-written YUV420 graphic block
    // (or non-Qiv allocator). InputSurface frames pass ColorBuffer handle directly with zero readback!
    const bool is_cpu_yuv_input = !unpacked ||
        (qiv_is_yuv420_drm_format(qh.drm_format) &&
         (qiv_gralloc_handle_usage(&qh) & QIV_GRALLOC_USAGE_SW_WRITE_MASK) != 0ULL);

    if (is_cpu_yuv_input) {
        const C2GraphicView r_view = graphic.map().get();
        if (!pack_graphic_view_to_nv12(r_view, width_, height_, in_nv12_scratch_)) {
            work->result = C2_CORRUPTED;
            work->workletsProcessed = 1u;
            return;
        }
        io.flags |= QIV_VIDEO_FLAG_CPU_YUV_IN;
        io.in_user_ptr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(in_nv12_scratch_.data()));
        io.in_bytes = static_cast<uint32_t>(in_nv12_scratch_.size());
    } else {
        // Pure GPU InputSurface encode path: zero graphic.map(), zero host CPU readback!
        io.color_buffer_id = qh.host_handle;
        std::memcpy(io.cb_token, qh.cb_token, QIV_VIDEO_TOKEN_BYTES);
    }

    constexpr uint32_t kMaxBackpressureRetries = 8u;
    const QivVideoSubmitIoctl base_io = io;
    bool emitted_to_work = false;
    for (uint32_t attempt = 0u; ; ++attempt) {
        io = base_io;
        if (!client_->submit(io)) {
            signalled_error_ = true;
            work->result = C2_CORRUPTED;
            work->workletsProcessed = 1u;
            return;
        }
        if (io.status == QIV_VIDEO_STATUS_OK &&
            (io.out_flags & QIV_VIDEO_FLAG_INPUT_NOT_CONSUMED) != 0u &&
            (io.out_flags & QIV_VIDEO_FLAG_OUTPUT_READY) != 0u && io.out_bytes > 0u &&
            !emitted_to_work) {
            emitted_to_work = emit_encoded_output(io, pool, work, /*is_eos=*/false);
        }
        if (qiv_c2_should_retry_submit(io.status, io.out_flags, attempt, kMaxBackpressureRetries)) {
            usleep(5000u);
            continue;
        }
        break;
    }

    if (io.status != QIV_VIDEO_STATUS_OK) {
        ALOGW("QivC2Encoder(%s): host submit_encode failed status=%d", desc_.name, io.status);
        work->result = C2_CORRUPTED;
        work->workletsProcessed = 1u;
        return;
    }

    if (eos) {
        std::vector<DrainedPacket> drained;
        if (!emitted_to_work && (io.out_flags & QIV_VIDEO_FLAG_OUTPUT_READY) != 0u &&
            io.out_bytes > 0u && io.out_bytes <= out_bitstream_scratch_.size()) {
            DrainedPacket pkt{};
            pkt.bytes.assign(out_bitstream_scratch_.begin(),
                             out_bitstream_scratch_.begin() + io.out_bytes);
            pkt.pts_us = io.out_pts_us;
            pkt.out_flags = io.out_flags;
            drained.push_back(std::move(pkt));
        }
        if (!emitted_to_work) {
            drain_and_emit_eos(drained, pool, work);
        } else {
            // Earlier backpressure retry already populated work; mark it EOS and drain extras via clone.
            std::vector<DrainedPacket> extra;
            if (client_ && session_id_ != 0u) {
                for (uint32_t i = 0u; i < kMaxDrainIterations; ++i) {
                    QivVideoSubmitIoctl dio{};
                    dio.opcode = QIV_VIDEO_OP_DRAIN;
                    dio.session_id = session_id_;
                    dio.out_user_ptr = static_cast<uint64_t>(
                        reinterpret_cast<uintptr_t>(out_bitstream_scratch_.data()));
                    dio.out_capacity_bytes = static_cast<uint32_t>(out_bitstream_scratch_.size());
                    if (!client_->drain(dio) || dio.status != QIV_VIDEO_STATUS_OK ||
                        (dio.out_flags & QIV_VIDEO_FLAG_OUTPUT_READY) == 0u ||
                        dio.out_bytes == 0u || dio.out_bytes > out_bitstream_scratch_.size()) {
                        break;
                    }
                    DrainedPacket pkt{};
                    pkt.bytes.assign(out_bitstream_scratch_.begin(),
                                     out_bitstream_scratch_.begin() + dio.out_bytes);
                    pkt.pts_us = dio.out_pts_us;
                    pkt.out_flags = dio.out_flags;
                    extra.push_back(std::move(pkt));
                }
            }
            const uint64_t frame_index = work->input.ordinal.frameIndex.peeku();
            for (const auto& pkt : extra) {
                cloneAndSend(
                    frame_index, work,
                    [this, &pkt, &pool](const std::unique_ptr<C2Work>& cloned) {
                        (void)emit_encoded_span(
                            pkt.bytes, pkt.pts_us, pkt.out_flags, pool, cloned, /*is_eos=*/false);
                    });
            }
            work->worklets.front()->output.flags = C2FrameData::FLAG_END_OF_STREAM;
        }
        return;
    }

    if ((io.out_flags & QIV_VIDEO_FLAG_OUTPUT_READY) != 0u && io.out_bytes > 0u) {
        if (!emitted_to_work) {
            (void)emit_encoded_output(io, pool, work, /*is_eos=*/false);
        }
    } else if (!emitted_to_work) {
        work->worklets.front()->output.flags = static_cast<C2FrameData::flags_t>(0u);
        work->worklets.front()->output.buffers.clear();
        work->workletsProcessed = 1u;
        work->result = C2_OK;
    }
}

c2_status_t QivC2Encoder::drain(
    uint32_t drain_mode,
    const std::shared_ptr<C2BlockPool>& /*pool*/) {
    if (drain_mode == DRAIN_CHAIN) {
        return C2_OMITTED;
    }
    if (client_ && session_id_ != 0u) {
        QivVideoSubmitIoctl dio{};
        dio.opcode = QIV_VIDEO_OP_DRAIN;
        dio.session_id = session_id_;
        dio.out_user_ptr = static_cast<uint64_t>(
            reinterpret_cast<uintptr_t>(out_bitstream_scratch_.data()));
        dio.out_capacity_bytes = static_cast<uint32_t>(out_bitstream_scratch_.size());
        (void)client_->drain(dio);
    }
    return C2_OK;
}

} // namespace qiv::codec2

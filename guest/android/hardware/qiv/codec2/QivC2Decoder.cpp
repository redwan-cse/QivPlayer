// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#define LOG_TAG "QivC2Decoder"

#include "QivC2Decoder.hpp"

#include <C2AllocatorGralloc.h>
#include <C2PlatformSupport.h>
#include <android-C2Buffer.h>
#include <cutils/native_handle.h>
#include <log/log.h>
#include <media/stagefright/foundation/MediaDefs.h>
#include <system/graphics.h>
#include <unistd.h>

#include <algorithm>
#include <cstring>

namespace qiv::codec2 {

namespace {

constexpr uint32_t kDefaultOutputDelay = 4u;
constexpr uint32_t kMaxOutputDelay = 16u;
constexpr uint32_t kMinInputBufferSize = 2u * 1024u * 1024u;
constexpr uint32_t kMaxDrainIterations = 32u;

using NativeHandlePtr = std::unique_ptr<native_handle_t, decltype(&native_handle_delete)>;

size_t compute_nv12_bytes(uint32_t w, uint32_t h) noexcept {
    const uint64_t y_bytes = static_cast<uint64_t>(w) * static_cast<uint64_t>(h);
    const uint64_t uv_bytes = y_bytes / 2ULL;
    return static_cast<size_t>(std::min<uint64_t>(y_bytes + uv_bytes, QIV_VIDEO_MAX_RAW_YUV_BYTES));
}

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

class QivC2Decoder::IntfImpl final : public android::SimpleInterface<void>::BaseParams {
public:
    IntfImpl(
        const QivC2CodecDescriptor& desc,
        const std::shared_ptr<C2ReflectorHelper>& helper)
        : android::SimpleInterface<void>::BaseParams(
              helper,
              desc.name,
              C2Component::KIND_DECODER,
              C2Component::DOMAIN_VIDEO,
              desc.media_type) {
        noPrivateBuffers();
        noInputReferences();
        noOutputReferences();
        noInputLatency();
        noTimeStretch();

        addParameter(
            DefineParam(mActualOutputDelay, C2_PARAMKEY_OUTPUT_DELAY)
                .withDefault(new C2PortActualDelayTuning::output(kDefaultOutputDelay))
                .withFields({C2F(mActualOutputDelay, value).inRange(0u, kMaxOutputDelay)})
                .withSetter(android::Setter<decltype(*mActualOutputDelay)>::StrictValueWithNoDeps)
                .build());

        addParameter(
            DefineParam(mAttrib, C2_PARAMKEY_COMPONENT_ATTRIBUTES)
                .withConstValue(new C2ComponentAttributesSetting(C2Component::ATTRIB_IS_TEMPORAL))
                .build());

        addParameter(
            DefineParam(mSize, C2_PARAMKEY_PICTURE_SIZE)
                .withDefault(new C2StreamPictureSizeInfo::output(0u, 320u, 240u))
                .withFields({
                    C2F(mSize, width).inRange(QIV_VIDEO_MIN_DIM, QIV_VIDEO_MAX_WIDTH, 2u),
                    C2F(mSize, height).inRange(QIV_VIDEO_MIN_DIM, QIV_VIDEO_MAX_HEIGHT, 2u),
                })
                .withSetter(SizeSetter)
                .build());

        addParameter(
            DefineParam(mMaxSize, C2_PARAMKEY_MAX_PICTURE_SIZE)
                .withDefault(new C2StreamMaxPictureSizeTuning::output(0u, 1920u, 1080u))
                .withFields({
                    C2F(mMaxSize, width).inRange(QIV_VIDEO_MIN_DIM, QIV_VIDEO_MAX_WIDTH, 2u),
                    C2F(mMaxSize, height).inRange(QIV_VIDEO_MIN_DIM, QIV_VIDEO_MAX_HEIGHT, 2u),
                })
                .withSetter(MaxPictureSizeSetter, mSize)
                .build());

        configure_profile_level(desc.codec_id);

        addParameter(
            DefineParam(mMaxInputSize, C2_PARAMKEY_INPUT_MAX_BUFFER_SIZE)
                .withDefault(new C2StreamMaxBufferSizeInfo::input(0u, kMinInputBufferSize))
                .withFields({C2F(mMaxInputSize, value).any()})
                .calculatedAs(MaxInputSizeSetter, mMaxSize)
                .build());

        std::shared_ptr<C2StreamColorInfo::output> default_color_info =
            C2StreamColorInfo::output::AllocShared(
                {C2ChromaOffsetStruct::ITU_YUV_420_0()},
                0u, 8u /* bitDepth */, C2Color::YUV_420);
        helper->addStructDescriptors<C2ChromaOffsetStruct>();
        addParameter(
            DefineParam(mColorInfo, C2_PARAMKEY_CODED_COLOR_INFO)
                .withConstValue(default_color_info)
                .build());

        addParameter(
            DefineParam(mDefaultColorAspects, C2_PARAMKEY_DEFAULT_COLOR_ASPECTS)
                .withDefault(new C2StreamColorAspectsTuning::output(
                    0u, C2Color::RANGE_UNSPECIFIED, C2Color::PRIMARIES_UNSPECIFIED,
                    C2Color::TRANSFER_UNSPECIFIED, C2Color::MATRIX_UNSPECIFIED))
                .withFields({
                    C2F(mDefaultColorAspects, range).inRange(
                        C2Color::RANGE_UNSPECIFIED, C2Color::RANGE_OTHER),
                    C2F(mDefaultColorAspects, primaries).inRange(
                        C2Color::PRIMARIES_UNSPECIFIED, C2Color::PRIMARIES_OTHER),
                    C2F(mDefaultColorAspects, transfer).inRange(
                        C2Color::TRANSFER_UNSPECIFIED, C2Color::TRANSFER_OTHER),
                    C2F(mDefaultColorAspects, matrix).inRange(
                        C2Color::MATRIX_UNSPECIFIED, C2Color::MATRIX_OTHER),
                })
                .withSetter(DefaultColorAspectsSetter)
                .build());

        addParameter(
            DefineParam(mCodedColorAspects, C2_PARAMKEY_VUI_COLOR_ASPECTS)
                .withDefault(new C2StreamColorAspectsInfo::input(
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
                .withSetter(CodedColorAspectsSetter)
                .build());

        addParameter(
            DefineParam(mColorAspects, C2_PARAMKEY_COLOR_ASPECTS)
                .withDefault(new C2StreamColorAspectsInfo::output(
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
                .withSetter(ColorAspectsSetter, mDefaultColorAspects, mCodedColorAspects)
                .build());

        addParameter(
            DefineParam(mPixelFormat, C2_PARAMKEY_PIXEL_FORMAT)
                .withConstValue(new C2StreamPixelFormatInfo::output(
                    0u, HAL_PIXEL_FORMAT_YCBCR_420_888))
                .build());

        const uint64_t default_usage =
            android::C2AndroidMemoryUsage::FromGrallocUsage(QIV_GRALLOC_USAGE_VIDEO_DECODER).expected;
        addParameter(
            DefineParam(mUsage, C2_PARAMKEY_OUTPUT_STREAM_USAGE)
                .withDefault(new C2StreamUsageTuning::output(0u, default_usage))
                .withFields({C2F(mUsage, value).any()})
                .withSetter(UsageSetter)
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

    uint32_t getMaxWidth() {
        auto locked = lock();
        return mMaxSize->width;
    }

    uint32_t getMaxHeight() {
        auto locked = lock();
        return mMaxSize->height;
    }

    uint64_t getOutputUsage() {
        auto locked = lock();
        return mUsage->value;
    }

    uint32_t getColorAspectPacked() {
        auto locked = lock();
        return pack_color_aspect(*mColorAspects);
    }

    void setPictureSize(uint32_t w, uint32_t h) {
        auto locked = lock();
        mSize->width = std::clamp(w, QIV_VIDEO_MIN_DIM, QIV_VIDEO_MAX_WIDTH);
        mSize->height = std::clamp(h, QIV_VIDEO_MIN_DIM, QIV_VIDEO_MAX_HEIGHT);
    }

private:
    void configure_profile_level(uint32_t codec_id) {
        switch (codec_id) {
            case QIV_VIDEO_CODEC_ID_HEVC_DEC:
                addParameter(
                    DefineParam(mProfileLevel, C2_PARAMKEY_PROFILE_LEVEL)
                        .withDefault(new C2StreamProfileLevelInfo::input(
                            0u, C2Config::PROFILE_HEVC_MAIN, C2Config::LEVEL_HEVC_MAIN_5_1))
                        .withFields({
                            C2F(mProfileLevel, profile).oneOf({
                                C2Config::PROFILE_HEVC_MAIN,
                                C2Config::PROFILE_HEVC_MAIN_STILL,
                                C2Config::PROFILE_HEVC_MAIN_10,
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
                break;

            case QIV_VIDEO_CODEC_ID_VP9_DEC:
                addParameter(
                    DefineParam(mProfileLevel, C2_PARAMKEY_PROFILE_LEVEL)
                        .withDefault(new C2StreamProfileLevelInfo::input(
                            0u, C2Config::PROFILE_VP9_0, C2Config::LEVEL_VP9_5))
                        .withFields({
                            C2F(mProfileLevel, profile).oneOf({
                                C2Config::PROFILE_VP9_0,
                                C2Config::PROFILE_VP9_2,
                            }),
                            C2F(mProfileLevel, level).oneOf({
                                C2Config::LEVEL_VP9_1, C2Config::LEVEL_VP9_1_1,
                                C2Config::LEVEL_VP9_2, C2Config::LEVEL_VP9_2_1,
                                C2Config::LEVEL_VP9_3, C2Config::LEVEL_VP9_3_1,
                                C2Config::LEVEL_VP9_4, C2Config::LEVEL_VP9_4_1,
                                C2Config::LEVEL_VP9_5, C2Config::LEVEL_VP9_5_1,
                            }),
                        })
                        .withSetter(ProfileLevelSetter)
                        .build());
                break;

            case QIV_VIDEO_CODEC_ID_AV1_DEC:
                addParameter(
                    DefineParam(mProfileLevel, C2_PARAMKEY_PROFILE_LEVEL)
                        .withDefault(new C2StreamProfileLevelInfo::input(
                            0u, C2Config::PROFILE_AV1_0, C2Config::LEVEL_AV1_5_1))
                        .withFields({
                            C2F(mProfileLevel, profile).oneOf({
                                C2Config::PROFILE_AV1_0,
                                C2Config::PROFILE_AV1_1,
                            }),
                            C2F(mProfileLevel, level).oneOf({
                                C2Config::LEVEL_AV1_2, C2Config::LEVEL_AV1_2_1,
                                C2Config::LEVEL_AV1_3, C2Config::LEVEL_AV1_3_1,
                                C2Config::LEVEL_AV1_4, C2Config::LEVEL_AV1_4_1,
                                C2Config::LEVEL_AV1_5, C2Config::LEVEL_AV1_5_1,
                            }),
                        })
                        .withSetter(ProfileLevelSetter)
                        .build());
                break;

            case QIV_VIDEO_CODEC_ID_AVC_DEC:
            default:
                addParameter(
                    DefineParam(mProfileLevel, C2_PARAMKEY_PROFILE_LEVEL)
                        .withDefault(new C2StreamProfileLevelInfo::input(
                            0u, C2Config::PROFILE_AVC_CONSTRAINED_BASELINE, C2Config::LEVEL_AVC_5_2))
                        .withFields({
                            C2F(mProfileLevel, profile).oneOf({
                                C2Config::PROFILE_AVC_CONSTRAINED_BASELINE,
                                C2Config::PROFILE_AVC_BASELINE,
                                C2Config::PROFILE_AVC_MAIN,
                                C2Config::PROFILE_AVC_CONSTRAINED_HIGH,
                                C2Config::PROFILE_AVC_PROGRESSIVE_HIGH,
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
                break;
        }
    }

    static C2R SizeSetter(
        bool /*mayBlock*/,
        const C2P<C2StreamPictureSizeInfo::output>& old_me,
        C2P<C2StreamPictureSizeInfo::output>& me) {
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

    static C2R MaxPictureSizeSetter(
        bool /*mayBlock*/,
        C2P<C2StreamMaxPictureSizeTuning::output>& me,
        const C2P<C2StreamPictureSizeInfo::output>& size) {
        me.set().width = std::clamp(
            std::max(me.v.width, size.v.width), QIV_VIDEO_MIN_DIM, QIV_VIDEO_MAX_WIDTH);
        me.set().height = std::clamp(
            std::max(me.v.height, size.v.height), QIV_VIDEO_MIN_DIM, QIV_VIDEO_MAX_HEIGHT);
        return C2R::Ok();
    }

    static C2R MaxInputSizeSetter(
        bool /*mayBlock*/,
        C2P<C2StreamMaxBufferSizeInfo::input>& me,
        const C2P<C2StreamMaxPictureSizeTuning::output>& max_size) {
        const uint64_t approx =
            static_cast<uint64_t>(max_size.v.width) * static_cast<uint64_t>(max_size.v.height);
        me.set().value = static_cast<uint32_t>(std::clamp<uint64_t>(
            approx, kMinInputBufferSize, QIV_VIDEO_MAX_COMPRESSED_BYTES));
        return C2R::Ok();
    }

    static C2R ProfileLevelSetter(
        bool /*mayBlock*/,
        C2P<C2StreamProfileLevelInfo::input>& /*me*/) {
        return C2R::Ok();
    }

    static C2R DefaultColorAspectsSetter(
        bool /*mayBlock*/,
        C2P<C2StreamColorAspectsTuning::output>& me) {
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
        C2P<C2StreamColorAspectsInfo::input>& me) {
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

    static C2R ColorAspectsSetter(
        bool /*mayBlock*/,
        C2P<C2StreamColorAspectsInfo::output>& me,
        const C2P<C2StreamColorAspectsTuning::output>& def,
        const C2P<C2StreamColorAspectsInfo::input>& coded) {
        me.set().range = (coded.v.range == C2Color::RANGE_UNSPECIFIED) ? def.v.range : coded.v.range;
        me.set().primaries = (coded.v.primaries == C2Color::PRIMARIES_UNSPECIFIED)
            ? def.v.primaries : coded.v.primaries;
        me.set().transfer = (coded.v.transfer == C2Color::TRANSFER_UNSPECIFIED)
            ? def.v.transfer : coded.v.transfer;
        me.set().matrix = (coded.v.matrix == C2Color::MATRIX_UNSPECIFIED)
            ? def.v.matrix : coded.v.matrix;
        return C2R::Ok();
    }

    static C2R UsageSetter(
        bool /*mayBlock*/,
        C2P<C2StreamUsageTuning::output>& /*me*/) {
        return C2R::Ok();
    }

    std::shared_ptr<C2StreamProfileLevelInfo::input> mProfileLevel;
    std::shared_ptr<C2StreamPictureSizeInfo::output> mSize;
    std::shared_ptr<C2StreamMaxPictureSizeTuning::output> mMaxSize;
    std::shared_ptr<C2StreamMaxBufferSizeInfo::input> mMaxInputSize;
    std::shared_ptr<C2StreamColorInfo::output> mColorInfo;
    std::shared_ptr<C2StreamColorAspectsInfo::input> mCodedColorAspects;
    std::shared_ptr<C2StreamColorAspectsTuning::output> mDefaultColorAspects;
    std::shared_ptr<C2StreamColorAspectsInfo::output> mColorAspects;
    std::shared_ptr<C2StreamPixelFormatInfo::output> mPixelFormat;
    std::shared_ptr<C2StreamUsageTuning::output> mUsage;
};

std::shared_ptr<C2ComponentInterface> QivC2Decoder::create_interface(
    const QivC2CodecDescriptor& desc,
    c2_node_id_t id,
    const std::shared_ptr<C2ReflectorHelper>& helper) {
    return std::make_shared<android::SimpleInterface<IntfImpl>>(
        desc.name, id, std::make_shared<IntfImpl>(desc, helper));
}

QivC2Decoder::QivC2Decoder(
    const QivC2CodecDescriptor& desc,
    c2_node_id_t id,
    uint32_t client_uid,
    const std::shared_ptr<C2ReflectorHelper>& helper)
    : QivC2Decoder(desc, id, client_uid, std::make_shared<IntfImpl>(desc, helper)) {}

QivC2Decoder::QivC2Decoder(
    const QivC2CodecDescriptor& desc,
    c2_node_id_t id,
    uint32_t client_uid,
    const std::shared_ptr<IntfImpl>& intf_impl)
    : android::SimpleC2Component(
          std::make_shared<android::SimpleInterface<IntfImpl>>(desc.name, id, intf_impl)),
      desc_(desc),
      client_uid_(client_uid),
      intf_(intf_impl) {}

QivC2Decoder::~QivC2Decoder() {
    onRelease();
}

c2_status_t QivC2Decoder::onInit() {
    signalled_error_ = false;
    pending_frames_.clear();
    if (!client_) {
        client_ = QivVideoClient::open_default();
        if (!client_) {
            return C2_CORRUPTED;
        }
    }
    return C2_OK;
}

c2_status_t QivC2Decoder::onStop() {
    destroy_session_locked();
    pending_frames_.clear();
    signalled_error_ = false;
    return C2_OK;
}

void QivC2Decoder::onReset() {
    destroy_session_locked();
    pending_frames_.clear();
    nv12_scratch_.clear();
    signalled_error_ = false;
}

void QivC2Decoder::onRelease() {
    destroy_session_locked();
    pending_frames_.clear();
    nv12_scratch_.clear();
    client_.reset();
    signalled_error_ = false;
}

c2_status_t QivC2Decoder::onFlush_sm() {
    pending_frames_.clear();
    if (client_ && session_id_ != 0u) {
        QivVideoSubmitIoctl io{};
        io.opcode = QIV_VIDEO_OP_FLUSH;
        io.session_id = session_id_;
        (void)client_->flush(io);
    }
    return C2_OK;
}

bool QivC2Decoder::ensure_session_locked() {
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
    coded_width_ = width_;
    coded_height_ = height_;
    crop_ = C2Rect(width_, height_);

    QivVideoCreateSessionIoctl io{};
    io.codec_id = desc_.codec_id;
    io.width = width_;
    io.height = height_;
    io.on_behalf_uid = client_uid_;
    io.color_aspect = intf_->getColorAspectPacked();
    if (!client_->create_session(io) || io.status != QIV_VIDEO_STATUS_OK || io.session_id == 0u) {
        ALOGE("QivC2Decoder(%s): create_session(%ux%u, uid=%u) failed status=%d",
              desc_.name, width_, height_, client_uid_, io.status);
        return false;
    }
    session_id_ = io.session_id;
    return true;
}

void QivC2Decoder::destroy_session_locked() noexcept {
    if (client_ && session_id_ != 0u) {
        (void)client_->destroy_session(session_id_);
    }
    session_id_ = 0u;
}

bool QivC2Decoder::copy_nv12_to_graphic_block(
    const uint8_t* nv12_data,
    size_t nv12_bytes,
    uint32_t coded_w,
    uint32_t coded_h,
    const std::shared_ptr<C2GraphicBlock>& block) const noexcept {
    if (nv12_data == nullptr || !block || coded_w == 0u || coded_h == 0u) {
        return false;
    }
    const size_t y_plane_bytes = static_cast<size_t>(coded_w) * static_cast<size_t>(coded_h);
    const size_t uv_plane_bytes = y_plane_bytes / 2u;
    if (nv12_bytes < y_plane_bytes + uv_plane_bytes) {
        return false;
    }

    C2GraphicView w_view = block->map().get();
    if (w_view.error() != C2_OK) {
        return false;
    }
    const C2PlanarLayout layout = w_view.layout();
    if (layout.type != C2PlanarLayout::TYPE_YUV || layout.numPlanes < 3u) {
        return false;
    }

    const uint32_t copy_w = std::min(coded_w, block->width());
    const uint32_t copy_h = std::min(coded_h, block->height());

    uint8_t* dst_y = w_view.data()[C2PlanarLayout::PLANE_Y];
    uint8_t* dst_u = w_view.data()[C2PlanarLayout::PLANE_U];
    uint8_t* dst_v = w_view.data()[C2PlanarLayout::PLANE_V];
    if (dst_y == nullptr || dst_u == nullptr || dst_v == nullptr) {
        return false;
    }

    const int32_t y_row_inc = layout.planes[C2PlanarLayout::PLANE_Y].rowInc;
    const int32_t u_row_inc = layout.planes[C2PlanarLayout::PLANE_U].rowInc;
    const int32_t v_row_inc = layout.planes[C2PlanarLayout::PLANE_V].rowInc;
    const int32_t u_col_inc = layout.planes[C2PlanarLayout::PLANE_U].colInc;
    const int32_t v_col_inc = layout.planes[C2PlanarLayout::PLANE_V].colInc;
    if (!qiv_c2_validate_yuv420_strides(
            copy_w, copy_h, y_row_inc, u_row_inc, v_row_inc, u_col_inc, v_col_inc)) {
        return false;
    }

    for (uint32_t row = 0u; row < copy_h; ++row) {
        std::memcpy(dst_y + static_cast<size_t>(row) * static_cast<size_t>(y_row_inc),
                    nv12_data + static_cast<size_t>(row) * static_cast<size_t>(coded_w),
                    copy_w);
    }

    const uint8_t* src_uv = nv12_data + y_plane_bytes;
    const uint32_t chroma_w = (copy_w + 1u) / 2u;
    const uint32_t chroma_h = (copy_h + 1u) / 2u;
    for (uint32_t row = 0u; row < chroma_h; ++row) {
        const uint8_t* src_row = src_uv + static_cast<size_t>(row) * static_cast<size_t>(coded_w);
        uint8_t* du_row = dst_u + static_cast<size_t>(row) * static_cast<size_t>(u_row_inc);
        uint8_t* dv_row = dst_v + static_cast<size_t>(row) * static_cast<size_t>(v_row_inc);
        for (uint32_t col = 0u; col < chroma_w; ++col) {
            du_row[static_cast<size_t>(col) * static_cast<size_t>(u_col_inc)] = src_row[col * 2u];
            dv_row[static_cast<size_t>(col) * static_cast<size_t>(v_col_inc)] = src_row[col * 2u + 1u];
        }
    }
    return true;
}

bool QivC2Decoder::submit_one_output(
    const QivVideoSubmitIoctl& rsp,
    const std::shared_ptr<C2GraphicBlock>& block,
    bool cpu_yuv_mode,
    const std::unique_ptr<C2Work>& current_work,
    bool is_eos) {
    if (!block) {
        return false;
    }

    const uint32_t out_coded_w = (rsp.coded_width >= QIV_VIDEO_MIN_DIM) ? rsp.coded_width : width_;
    const uint32_t out_coded_h = (rsp.coded_height >= QIV_VIDEO_MIN_DIM) ? rsp.coded_height : height_;
    const auto vis = qiv_c2_visible_dims(
        out_coded_w, out_coded_h,
        rsp.crop_left, rsp.crop_top, rsp.crop_right, rsp.crop_bottom,
        width_, height_);
    const uint32_t vis_w = vis.width;
    const uint32_t vis_h = vis.height;

    // Both Surface mode and CPU NV12 mode output tightly cropped (vis_w x vis_h) images
    // anchored at (0, 0); clamp C2Rect strictly within block bounds to satisfy C2GraphicBuffer.
    const uint32_t clamped_w = std::min(vis_w, block->width());
    const uint32_t clamped_h = std::min(vis_h, block->height());
    const C2Rect block_crop = C2Rect(clamped_w, clamped_h).at(0u, 0u);
    (void)cpu_yuv_mode;

    const bool geom_changed =
        ((rsp.out_flags & QIV_VIDEO_FLAG_FORMAT_CHANGED) != 0u) ||
        (vis_w != width_) || (vis_h != height_) ||
        (out_coded_w != coded_width_) || (out_coded_h != coded_height_);

    if (geom_changed) {
        width_ = vis_w;
        height_ = vis_h;
        coded_width_ = out_coded_w;
        coded_height_ = out_coded_h;
        crop_ = block_crop;
        intf_->setPictureSize(width_, height_);
    }

    std::shared_ptr<C2Buffer> out_buffer = createGraphicBuffer(block, block_crop);
    auto fill_work = [this, out_buffer, geom_changed, block_crop, is_eos, out_pts = rsp.out_pts_us](
                         const std::unique_ptr<C2Work>& w) {
        w->worklets.front()->output.flags =
            is_eos ? C2FrameData::FLAG_END_OF_STREAM : static_cast<C2FrameData::flags_t>(0u);
        w->worklets.front()->output.buffers.clear();
        w->worklets.front()->output.buffers.push_back(out_buffer);
        w->worklets.front()->output.ordinal = w->input.ordinal;
        if (out_pts != 0ULL) {
            w->worklets.front()->output.ordinal.timestamp = out_pts;
        }
        if (geom_changed) {
            w->worklets.front()->output.configUpdate.push_back(
                std::make_unique<C2StreamPictureSizeInfo::output>(0u, width_, height_));
            w->worklets.front()->output.configUpdate.push_back(
                std::make_unique<C2StreamCropRectInfo::output>(0u, block_crop));
        }
        w->workletsProcessed = 1u;
        w->result = C2_OK;
    };

    if (current_work && (pending_frames_.empty() ||
                         rsp.out_pts_us == current_work->input.ordinal.timestamp.peeku())) {
        fill_work(current_work);
        return true;
    }

    // Match buffered work item by timestamp, falling back to oldest pending frame (FIFO).
    auto it = pending_frames_.begin();
    for (auto cur = pending_frames_.begin(); cur != pending_frames_.end(); ++cur) {
        if (cur->timestamp_us == rsp.out_pts_us) {
            it = cur;
            break;
        }
    }
    if (it != pending_frames_.end()) {
        const uint64_t matched_idx = it->frame_index;
        pending_frames_.erase(it);
        finish(matched_idx, fill_work);
        return false; // current_work was NOT filled directly
    }

    if (current_work) {
        fill_work(current_work);
        return true;
    }
    return false;
}

void QivC2Decoder::drain_remaining(
    const std::shared_ptr<C2BlockPool>& pool,
    const std::unique_ptr<C2Work>* eos_work) {
    if (!client_ || session_id_ == 0u || !pool) {
        return;
    }

    const bool want_cpu_read = (intf_->getOutputUsage() & C2MemoryUsage::CPU_READ) != 0ULL;
    for (uint32_t iter = 0u; iter < kMaxDrainIterations; ++iter) {
        QivVideoSubmitIoctl io{};
        io.opcode = QIV_VIDEO_OP_DRAIN;
        io.session_id = session_id_;

        std::shared_ptr<C2GraphicBlock> block;
        bool cpu_yuv_mode = want_cpu_read;
        if (!want_cpu_read) {
            const C2MemoryUsage fetch_usage =
                android::C2AndroidMemoryUsage::FromGrallocUsage(QIV_GRALLOC_USAGE_VIDEO_DECODER);
            if (pool->fetchGraphicBlock(width_, height_, HAL_PIXEL_FORMAT_YCBCR_420_888,
                                        fetch_usage, &block) != C2_OK || !block) {
                break;
            }
            NativeHandlePtr nh(android::UnwrapNativeCodec2GrallocHandle(block->handle()),
                               &native_handle_delete);
            QivGrallocHandle qh{};
            const bool unpacked = nh && qiv_c2_unpack_gralloc_handle(
                nh->version, nh->numFds, nh->numInts, nh->data, qh);
            if (unpacked && (qiv_gralloc_handle_usage(&qh) & QIV_GRALLOC_USAGE_SW_READ_MASK) == 0ULL) {
                io.color_buffer_id = qh.host_handle;
                std::memcpy(io.cb_token, qh.cb_token, QIV_VIDEO_TOKEN_BYTES);
            } else {
                cpu_yuv_mode = true;
            }
        }

        if (cpu_yuv_mode) {
            const size_t cap = std::max(
                compute_nv12_bytes(coded_width_, coded_height_),
                compute_nv12_bytes(intf_->getMaxWidth(), intf_->getMaxHeight()));
            if (nv12_scratch_.size() < cap) {
                nv12_scratch_.resize(cap);
            }
            io.flags |= QIV_VIDEO_FLAG_CPU_YUV_OUT;
            io.out_user_ptr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(nv12_scratch_.data()));
            io.out_capacity_bytes = static_cast<uint32_t>(nv12_scratch_.size());
        }

        if (!client_->drain(io) || io.status != QIV_VIDEO_STATUS_OK ||
            (io.out_flags & QIV_VIDEO_FLAG_OUTPUT_READY) == 0u) {
            break;
        }

        if (cpu_yuv_mode) {
            const auto vis = qiv_c2_visible_dims(
                io.coded_width, io.coded_height,
                io.crop_left, io.crop_top, io.crop_right, io.crop_bottom,
                width_, height_);
            if (!block || block->width() < vis.width || block->height() < vis.height) {
                block.reset();
                const C2MemoryUsage cpu_usage{C2MemoryUsage::CPU_READ, C2MemoryUsage::CPU_WRITE};
                if (pool->fetchGraphicBlock(vis.width, vis.height, HAL_PIXEL_FORMAT_YCBCR_420_888,
                                            cpu_usage, &block) != C2_OK || !block) {
                    break;
                }
            }
            if (!copy_nv12_to_graphic_block(nv12_scratch_.data(), io.out_bytes, vis.width, vis.height, block)) {
                break;
            }
        }

        if (!pending_frames_.empty()) {
            const std::unique_ptr<C2Work> null_work;
            (void)submit_one_output(io, block, cpu_yuv_mode, null_work, /*is_eos=*/false);
        } else if (eos_work != nullptr && *eos_work && (*eos_work)->workletsProcessed == 0u) {
            (void)submit_one_output(io, block, cpu_yuv_mode, *eos_work, /*is_eos=*/true);
            break;
        } else {
            break;
        }
    }

    // Complete any remaining unmatched pending frames cleanly so clients never hang on EOS.
    while (!pending_frames_.empty()) {
        const uint64_t idx = pending_frames_.front().frame_index;
        pending_frames_.pop_front();
        finish(idx, [](const std::unique_ptr<C2Work>& w) {
            w->worklets.front()->output.flags = C2FrameData::FLAG_DROP_FRAME;
            w->worklets.front()->output.buffers.clear();
            w->worklets.front()->output.ordinal = w->input.ordinal;
            w->workletsProcessed = 1u;
            w->result = C2_OK;
        });
    }
}

void QivC2Decoder::process(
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
    const bool codec_config = (work->input.flags & C2FrameData::FLAG_CODEC_CONFIG) != 0u;

    std::shared_ptr<C2ReadView> r_view;
    size_t in_size = 0u;
    if (!work->input.buffers.empty() && work->input.buffers[0]) {
        const auto lin_blocks = work->input.buffers[0]->data().linearBlocks();
        if (!lin_blocks.empty()) {
            r_view = std::make_shared<C2ReadView>(lin_blocks.front().map().get());
            if (r_view->error() == C2_OK) {
                in_size = r_view->capacity();
            }
        }
    }

    if (in_size > QIV_VIDEO_MAX_COMPRESSED_BYTES) {
        ALOGW("QivC2Decoder(%s): rejecting oversized input frame (%zu bytes)", desc_.name, in_size);
        work->result = C2_BAD_VALUE;
        work->workletsProcessed = 1u;
        return;
    }

    if (in_size == 0u) {
        if (eos) {
            drain_remaining(pool, &work);
            if (work->workletsProcessed == 0u) {
                work->worklets.front()->output.flags = C2FrameData::FLAG_END_OF_STREAM;
                work->worklets.front()->output.buffers.clear();
                work->worklets.front()->output.ordinal = work->input.ordinal;
                work->workletsProcessed = 1u;
                work->result = C2_OK;
            }
        } else {
            work->workletsProcessed = 1u;
        }
        return;
    }

    if (!ensure_session_locked()) {
        signalled_error_ = true;
        work->result = C2_CORRUPTED;
        work->workletsProcessed = 1u;
        return;
    }

    // Codec configuration (SPS/PPS/VPS): feed to host MFT and complete immediately.
    if (codec_config) {
        QivVideoSubmitIoctl io{};
        io.opcode = QIV_VIDEO_OP_SUBMIT_DECODE;
        io.flags = QIV_VIDEO_FLAG_CODEC_CONFIG;
        io.session_id = session_id_;
        io.in_user_ptr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(r_view->data()));
        io.in_bytes = static_cast<uint32_t>(in_size);
        io.pts_us = work->input.ordinal.timestamp.peeku();
        if (!client_->submit(io)) {
            signalled_error_ = true;
            work->result = C2_CORRUPTED;
            work->workletsProcessed = 1u;
            return;
        }
        work->worklets.front()->output.flags = work->input.flags;
        work->worklets.front()->output.buffers.clear();
        work->workletsProcessed = 1u;
        work->result = C2_OK;
        return;
    }

    const bool want_cpu_read = (intf_->getOutputUsage() & C2MemoryUsage::CPU_READ) != 0ULL;
    bool cpu_yuv_mode = want_cpu_read;
    std::shared_ptr<C2GraphicBlock> surface_block;
    QivVideoSubmitIoctl io{};

    auto prepare_decode_io = [&](bool allow_full_cpu_cap) -> c2_status_t {
        io = QivVideoSubmitIoctl{};
        io.opcode = QIV_VIDEO_OP_SUBMIT_DECODE;
        io.session_id = session_id_;
        io.in_user_ptr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(r_view->data()));
        io.in_bytes = static_cast<uint32_t>(in_size);
        io.pts_us = work->input.ordinal.timestamp.peeku();
        if (eos) {
            io.flags |= QIV_VIDEO_FLAG_EOS;
        }

        surface_block.reset();
        cpu_yuv_mode = want_cpu_read;
        if (!want_cpu_read) {
            const C2MemoryUsage fetch_usage =
                android::C2AndroidMemoryUsage::FromGrallocUsage(QIV_GRALLOC_USAGE_VIDEO_DECODER);
            const c2_status_t ferr = pool->fetchGraphicBlock(
                width_, height_, HAL_PIXEL_FORMAT_YCBCR_420_888, fetch_usage, &surface_block);
            if (ferr != C2_OK || !surface_block) {
                return (ferr == C2_BLOCKING) ? C2_TIMED_OUT : ferr;
            }
            NativeHandlePtr nh(android::UnwrapNativeCodec2GrallocHandle(surface_block->handle()),
                               &native_handle_delete);
            QivGrallocHandle qh{};
            const bool unpacked = nh && qiv_c2_unpack_gralloc_handle(
                nh->version, nh->numFds, nh->numInts, nh->data, qh);
            if (unpacked && (qiv_gralloc_handle_usage(&qh) & QIV_GRALLOC_USAGE_SW_READ_MASK) == 0ULL) {
                io.color_buffer_id = qh.host_handle;
                std::memcpy(io.cb_token, qh.cb_token, QIV_VIDEO_TOKEN_BYTES);
            } else {
                cpu_yuv_mode = true;
            }
        }

        if (cpu_yuv_mode) {
            const size_t cap = allow_full_cpu_cap
                ? static_cast<size_t>(QIV_VIDEO_MAX_RAW_YUV_BYTES)
                : std::max(compute_nv12_bytes(coded_width_, coded_height_),
                           compute_nv12_bytes(intf_->getMaxWidth(), intf_->getMaxHeight()));
            if (nv12_scratch_.size() < cap) {
                nv12_scratch_.resize(cap);
            }
            io.flags |= QIV_VIDEO_FLAG_CPU_YUV_OUT;
            io.out_user_ptr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(nv12_scratch_.data()));
            io.out_capacity_bytes = static_cast<uint32_t>(nv12_scratch_.size());
        }
        return C2_OK;
    };

    constexpr uint32_t kMaxBackpressureRetries = 8u;
    bool grew_cpu_scratch = false;
    for (uint32_t attempt = 0u; ; ++attempt) {
        const c2_status_t prep_rc = prepare_decode_io(grew_cpu_scratch);
        if (prep_rc != C2_OK) {
            work->result = prep_rc;
            work->workletsProcessed = 1u;
            return;
        }
        if (!client_->submit(io)) {
            signalled_error_ = true;
            work->result = C2_CORRUPTED;
            work->workletsProcessed = 1u;
            return;
        }
        // Adaptive upscale in CPU ByteBuffer mode (e.g. 1080p -> 4K): grow scratch once and retry.
        if (cpu_yuv_mode && io.status == QIV_VIDEO_STATUS_EINVAL && !grew_cpu_scratch &&
            nv12_scratch_.size() < QIV_VIDEO_MAX_RAW_YUV_BYTES) {
            grew_cpu_scratch = true;
            continue;
        }
        // If host drained an output frame while rejecting the input due to backpressure, emit that
        // drained frame to pending_frames_ first and retry submitting the current input packet!
        if (io.status == QIV_VIDEO_STATUS_OK &&
            (io.out_flags & QIV_VIDEO_FLAG_INPUT_NOT_CONSUMED) != 0u &&
            (io.out_flags & QIV_VIDEO_FLAG_OUTPUT_READY) != 0u) {
            std::shared_ptr<C2GraphicBlock> drained_block = surface_block;
            bool ok_copy = true;
            if (cpu_yuv_mode) {
                const auto vis = qiv_c2_visible_dims(
                    io.coded_width, io.coded_height,
                    io.crop_left, io.crop_top, io.crop_right, io.crop_bottom,
                    width_, height_);
                if (!drained_block || drained_block->width() < vis.width || drained_block->height() < vis.height) {
                    drained_block.reset();
                    const C2MemoryUsage cpu_usage{C2MemoryUsage::CPU_READ, C2MemoryUsage::CPU_WRITE};
                    ok_copy = (pool->fetchGraphicBlock(
                        vis.width, vis.height, HAL_PIXEL_FORMAT_YCBCR_420_888, cpu_usage, &drained_block) == C2_OK) &&
                        static_cast<bool>(drained_block);
                }
                if (ok_copy) {
                    ok_copy = copy_nv12_to_graphic_block(
                        nv12_scratch_.data(), io.out_bytes, vis.width, vis.height, drained_block);
                }
            }
            if (ok_copy && drained_block && !pending_frames_.empty()) {
                const std::unique_ptr<C2Work> null_work;
                (void)submit_one_output(io, drained_block, cpu_yuv_mode, null_work, /*is_eos=*/false);
            }
        }
        if (qiv_c2_should_retry_submit(io.status, io.out_flags, attempt, kMaxBackpressureRetries)) {
            usleep(5000u);
            continue;
        }
        break;
    }

    if (io.status != QIV_VIDEO_STATUS_OK) {
        ALOGW("QivC2Decoder(%s): host submit_decode returned status=%d", desc_.name, io.status);
        // Drop malformed frame gracefully rather than crashing the HAL process.
        work->worklets.front()->output.flags =
            eos ? C2FrameData::FLAG_END_OF_STREAM : C2FrameData::FLAG_DROP_FRAME;
        work->worklets.front()->output.buffers.clear();
        work->workletsProcessed = 1u;
        work->result = C2_OK;
        return;
    }

    if ((io.out_flags & QIV_VIDEO_FLAG_OUTPUT_READY) != 0u) {
        std::shared_ptr<C2GraphicBlock> out_block = surface_block;
        if (cpu_yuv_mode) {
            const auto vis = qiv_c2_visible_dims(
                io.coded_width, io.coded_height,
                io.crop_left, io.crop_top, io.crop_right, io.crop_bottom,
                width_, height_);
            if (!out_block || out_block->width() < vis.width || out_block->height() < vis.height) {
                out_block.reset();
                const C2MemoryUsage cpu_usage{C2MemoryUsage::CPU_READ, C2MemoryUsage::CPU_WRITE};
                const c2_status_t ferr = pool->fetchGraphicBlock(
                    vis.width, vis.height, HAL_PIXEL_FORMAT_YCBCR_420_888, cpu_usage, &out_block);
                if (ferr != C2_OK || !out_block) {
                    work->result = ferr;
                    work->workletsProcessed = 1u;
                    return;
                }
            }
            if (!copy_nv12_to_graphic_block(nv12_scratch_.data(), io.out_bytes, vis.width, vis.height, out_block)) {
                ALOGE("QivC2Decoder(%s): copy_nv12_to_graphic_block failed vis=%ux%u coded=%ux%u bytes=%u",
                      desc_.name, vis.width, vis.height, io.coded_width, io.coded_height, io.out_bytes);
                work->result = C2_CORRUPTED;
                work->workletsProcessed = 1u;
                return;
            }
        }

        const bool filled_current = submit_one_output(io, out_block, cpu_yuv_mode, work, eos);
        if (!filled_current) {
            pending_frames_.push_back(PendingFrame{
                work->input.ordinal.frameIndex.peeku(),
                work->input.ordinal.timestamp.peeku(),
            });
            work->workletsProcessed = 0u;
        }
    } else {
        // Frame buffered in decoder DPB; keep work pending until output emerges or drain runs.
        pending_frames_.push_back(PendingFrame{
            work->input.ordinal.frameIndex.peeku(),
            work->input.ordinal.timestamp.peeku(),
        });
        work->workletsProcessed = 0u;
    }

    if (eos) {
        if (work->workletsProcessed == 0u && !pending_frames_.empty() &&
            pending_frames_.back().frame_index == work->input.ordinal.frameIndex.peeku()) {
            pending_frames_.pop_back();
        }
        drain_remaining(pool, &work);
        if (work->workletsProcessed == 0u) {
            work->worklets.front()->output.flags = C2FrameData::FLAG_END_OF_STREAM;
            work->worklets.front()->output.buffers.clear();
            work->worklets.front()->output.ordinal = work->input.ordinal;
            work->workletsProcessed = 1u;
            work->result = C2_OK;
        }
    }
}

c2_status_t QivC2Decoder::drain(
    uint32_t drain_mode,
    const std::shared_ptr<C2BlockPool>& pool) {
    if (drain_mode == DRAIN_CHAIN) {
        return C2_OMITTED;
    }
    drain_remaining(pool, nullptr);
    return C2_OK;
}

} // namespace qiv::codec2

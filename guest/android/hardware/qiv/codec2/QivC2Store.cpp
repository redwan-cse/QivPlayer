// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "QivC2Store.hpp"

#include "QivC2Decoder.hpp"
#include "QivC2Encoder.hpp"
#include "qiv_c2_catalog.hpp"
#include "qiv_video_client.hpp"

#include <C2Config.h>
#include <SimpleC2Interface.h>
#include <android/binder_ibinder.h>
#include <log/log.h>

#include <cstring>

namespace qiv::codec2 {

class QivC2Store::StoreInterface final : public C2InterfaceHelper {
public:
    explicit StoreInterface(const std::shared_ptr<C2ReflectorHelper>& helper)
        : C2InterfaceHelper(helper) {
        setDerivedInstance(this);

        addParameter(
            DefineParam(mIonUsageInfo, "ion-usage")
                .withDefault(new C2StoreIonUsageInfo())
                .withFields({
                    C2F(mIonUsageInfo, usage).flags(
                        {C2MemoryUsage::CPU_READ | C2MemoryUsage::CPU_WRITE}),
                    C2F(mIonUsageInfo, capacity).inRange(0, UINT32_MAX, 1024),
                    C2F(mIonUsageInfo, heapMask).any(),
                    C2F(mIonUsageInfo, allocFlags).flags({}),
                    C2F(mIonUsageInfo, minAlignment).equalTo(0),
                })
                .withSetter(SetIonUsage)
                .build());

        addParameter(
            DefineParam(mDmaBufUsageInfo, "dmabuf-usage")
                .withDefault(C2StoreDmaBufUsageInfo::AllocShared(128))
                .withFields({
                    C2F(mDmaBufUsageInfo, m.usage).flags(
                        {C2MemoryUsage::CPU_READ | C2MemoryUsage::CPU_WRITE}),
                    C2F(mDmaBufUsageInfo, m.capacity).inRange(0, UINT32_MAX, 1024),
                    C2F(mDmaBufUsageInfo, m.allocFlags).flags({}),
                    C2F(mDmaBufUsageInfo, m.heapName).any(),
                })
                .withSetter(SetDmaBufUsage)
                .build());
    }

private:
    static C2R SetIonUsage(bool /*mayBlock*/, C2P<C2StoreIonUsageInfo>& me) {
        me.set().heapMask = ~0u;
        me.set().allocFlags = 0u;
        me.set().minAlignment = 0u;
        return C2R::Ok();
    }

    static C2R SetDmaBufUsage(bool /*mayBlock*/, C2P<C2StoreDmaBufUsageInfo>& me) {
        const size_t cap = me.v.flexCount();
        if (cap > 0u) {
            std::strncpy(me.set().m.heapName, "system", cap - 1u);
            me.set().m.heapName[cap - 1u] = '\0';
        }
        me.set().m.allocFlags = 0u;
        return C2R::Ok();
    }

    std::shared_ptr<C2StoreIonUsageInfo> mIonUsageInfo;
    std::shared_ptr<C2StoreDmaBufUsageInfo> mDmaBufUsageInfo;
};

QivC2Store::QivC2Store()
    : reflector_(std::make_shared<C2ReflectorHelper>()),
      interface_(std::make_unique<StoreInterface>(reflector_)) {
    auto client = QivVideoClient::open_default();
    if (client) {
        QivVideoCaps caps{};
        if (client->get_caps(caps)) {
            supported_codecs_mask_ = caps.supported_codecs_mask;
            ALOGI("QivC2Store: host /dev/qiv_video caps mask=0x%x max_sessions=%u max_dim=%ux%u",
                  caps.supported_codecs_mask, caps.max_sessions, caps.max_width, caps.max_height);
        } else {
            ALOGW("QivC2Store: QIV_VIDEO_IOC_GET_CAPS failed; registering 0 hardware codecs");
        }
    } else {
        ALOGI("QivC2Store: /dev/qiv_video unavailable; registering 0 hardware codecs (mediaswcodec fallback)");
    }
}

C2String QivC2Store::getName() const {
    return "default";
}

c2_status_t QivC2Store::createComponent(
    C2String name,
    std::shared_ptr<C2Component>* const component) {
    if (component == nullptr) {
        return C2_BAD_VALUE;
    }
    *component = nullptr;
    const QivC2CodecDescriptor* desc = qiv_c2_find_codec_by_name(name, supported_codecs_mask_);
    if (desc == nullptr) {
        return C2_NOT_FOUND;
    }

    // Capture Binder caller UID synchronously on the incoming Binder RPC thread so
    // per-app host video quotas charge the true requesting app, never the mediacodec daemon.
    const uint32_t client_uid = static_cast<uint32_t>(AIBinder_getCallingUid());
    const c2_node_id_t node_id = next_node_id_.fetch_add(1u, std::memory_order_relaxed);
    if (desc->is_encoder) {
        *component = std::make_shared<QivC2Encoder>(*desc, node_id, client_uid, reflector_);
    } else {
        *component = std::make_shared<QivC2Decoder>(*desc, node_id, client_uid, reflector_);
    }
    return C2_OK;
}

c2_status_t QivC2Store::createInterface(
    C2String name,
    std::shared_ptr<C2ComponentInterface>* const interface) {
    if (interface == nullptr) {
        return C2_BAD_VALUE;
    }
    *interface = nullptr;
    const QivC2CodecDescriptor* desc = qiv_c2_find_codec_by_name(name, supported_codecs_mask_);
    if (desc == nullptr) {
        return C2_NOT_FOUND;
    }
    const c2_node_id_t node_id = next_node_id_.fetch_add(1u, std::memory_order_relaxed);
    if (desc->is_encoder) {
        *interface = std::make_shared<android::SimpleInterface<QivC2Encoder::IntfImpl>>(
            desc->name, node_id, std::make_shared<QivC2Encoder::IntfImpl>(*desc, reflector_));
    } else {
        *interface = std::make_shared<android::SimpleInterface<QivC2Decoder::IntfImpl>>(
            desc->name, node_id, std::make_shared<QivC2Decoder::IntfImpl>(*desc, reflector_));
    }
    return C2_OK;
}

std::vector<std::shared_ptr<const C2Component::Traits>> QivC2Store::listComponents() {
    std::vector<std::shared_ptr<const C2Component::Traits>> out;
    const auto enabled = qiv_c2_list_enabled_codecs(supported_codecs_mask_);
    out.reserve(enabled.size());
    for (const auto& desc : enabled) {
        auto traits = std::make_shared<C2Component::Traits>();
        traits->name = desc.name;
        traits->domain = C2Component::DOMAIN_VIDEO;
        traits->kind = desc.is_encoder ? C2Component::KIND_ENCODER : C2Component::KIND_DECODER;
        traits->rank = desc.rank;
        traits->mediaType = desc.media_type;
        traits->owner = "default";
        out.push_back(std::move(traits));
    }
    return out;
}

c2_status_t QivC2Store::copyBuffer(
    std::shared_ptr<C2GraphicBuffer> /*src*/,
    std::shared_ptr<C2GraphicBuffer> /*dst*/) {
    return C2_OMITTED;
}

c2_status_t QivC2Store::query_sm(
    const std::vector<C2Param*>& stackParams,
    const std::vector<C2Param::Index>& heapParamIndices,
    std::vector<std::unique_ptr<C2Param>>* const heapParams) const {
    return interface_->query(stackParams, heapParamIndices, C2_MAY_BLOCK, heapParams);
}

c2_status_t QivC2Store::config_sm(
    const std::vector<C2Param*>& params,
    std::vector<std::unique_ptr<C2SettingResult>>* const failures) {
    return interface_->config(params, C2_MAY_BLOCK, failures);
}

std::shared_ptr<C2ParamReflector> QivC2Store::getParamReflector() const {
    return reflector_;
}

c2_status_t QivC2Store::querySupportedParams_nb(
    std::vector<std::shared_ptr<C2ParamDescriptor>>* const params) const {
    return interface_->querySupportedParams(params);
}

c2_status_t QivC2Store::querySupportedValues_sm(
    std::vector<C2FieldSupportedValuesQuery>& fields) const {
    return interface_->querySupportedValues(fields, C2_MAY_BLOCK);
}

} // namespace qiv::codec2

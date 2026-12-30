// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <C2Component.h>
#include <util/C2InterfaceHelper.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <vector>

namespace qiv::codec2 {

// AIDL Codec2 component store backed by /dev/qiv_video. Queries host capabilities once
// at startup and registers ONLY the codecs whose host D3D11/MF capability bit is set.
class QivC2Store final : public C2ComponentStore {
public:
    QivC2Store();
    ~QivC2Store() override = default;

    C2String getName() const override;

    c2_status_t createComponent(
        C2String name,
        std::shared_ptr<C2Component>* const component) override;

    c2_status_t createInterface(
        C2String name,
        std::shared_ptr<C2ComponentInterface>* const interface) override;

    std::vector<std::shared_ptr<const C2Component::Traits>> listComponents() override;

    c2_status_t copyBuffer(
        std::shared_ptr<C2GraphicBuffer> src,
        std::shared_ptr<C2GraphicBuffer> dst) override;

    c2_status_t query_sm(
        const std::vector<C2Param*>& stackParams,
        const std::vector<C2Param::Index>& heapParamIndices,
        std::vector<std::unique_ptr<C2Param>>* const heapParams) const override;

    c2_status_t config_sm(
        const std::vector<C2Param*>& params,
        std::vector<std::unique_ptr<C2SettingResult>>* const failures) override;

    std::shared_ptr<C2ParamReflector> getParamReflector() const override;

    c2_status_t querySupportedParams_nb(
        std::vector<std::shared_ptr<C2ParamDescriptor>>* const params) const override;

    c2_status_t querySupportedValues_sm(
        std::vector<C2FieldSupportedValuesQuery>& fields) const override;

private:
    class StoreInterface;

    std::shared_ptr<C2ReflectorHelper> reflector_;
    std::unique_ptr<StoreInterface> interface_;
    uint32_t supported_codecs_mask_ = 0u;
    std::atomic<c2_node_id_t> next_node_id_{1u};
};

} // namespace qiv::codec2

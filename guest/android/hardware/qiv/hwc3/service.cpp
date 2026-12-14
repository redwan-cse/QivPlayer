// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Minimal Android 16 AIDL Hardware Composer 3 (composer3-service.qiv) daemon entrypoint.
// Forces CLIENT composition and presents SurfaceFlinger's client target zero-copy via rcPostColorBuffer.

#include "composer.hpp"

#include <aidl/android/hardware/graphics/composer3/BnComposer.h>
#include <aidl/android/hardware/graphics/composer3/BnComposerClient.h>
#include <aidlcommonsupport/NativeHandle.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>
#include <cutils/properties.h>
#include <log/log.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

namespace qiv::hwc3 {

ComposerCallbacks make_asg_composer_callbacks();
bool extract_gralloc_color_buffer(const native_handle_t* raw, ColorBufferRef& out) noexcept;

namespace {

using namespace aidl::android::hardware::graphics::composer3;
namespace common = aidl::android::hardware::graphics::common;

constexpr int64_t kPrimaryDisplayId = 0;

ndk::ScopedAStatus unsupported() {
    return ndk::ScopedAStatus::fromServiceSpecificError(IComposerClient::EX_UNSUPPORTED);
}

DisplayConfig read_boot_display_config() noexcept {
    char w_buf[PROPERTY_VALUE_MAX]{};
    char h_buf[PROPERTY_VALUE_MAX]{};
    char dpi_buf[PROPERTY_VALUE_MAX]{};
    char hz_buf[PROPERTY_VALUE_MAX]{};
    property_get("ro.boot.qiv_width", w_buf, "");
    property_get("ro.boot.qiv_height", h_buf, "");
    property_get("ro.boot.qiv_dpi", dpi_buf, "");
    property_get("ro.boot.qiv_refresh_hz", hz_buf, "");
    const DisplayConfig cfg = parse_display_config(w_buf, h_buf, dpi_buf, hz_buf);
    ALOGI("QivComposer3: display config %ux%u @ %u dpi @ %u Hz",
          cfg.width, cfg.height, cfg.dpi, cfg.refresh_hz);
    return cfg;
}

class QivComposerClient final : public BnComposerClient {
public:
    QivComposerClient()
        : composer_(read_boot_display_config(), make_asg_composer_callbacks()) {}

    ~QivComposerClient() override {
        stop_vsync_thread();
    }

    ndk::ScopedAStatus createLayer(int64_t, int32_t, int64_t* out_layer) override {
        std::lock_guard lock(mu_);
        *out_layer = static_cast<int64_t>(composer_.create_layer());
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus createVirtualDisplay(
        int32_t, int32_t, common::PixelFormat, int32_t, VirtualDisplay*) override {
        return unsupported();
    }

    ndk::ScopedAStatus destroyLayer(int64_t, int64_t layer) override {
        std::lock_guard lock(mu_);
        (void)composer_.destroy_layer(static_cast<uint64_t>(layer));
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus destroyVirtualDisplay(int64_t) override {
        return unsupported();
    }

    ndk::ScopedAStatus executeCommands(
        const std::vector<DisplayCommand>& commands,
        std::vector<CommandResultPayload>* out_results) override {
        std::lock_guard lock(mu_);
        for (const auto& cmd : commands) {
            for (const auto& lc : cmd.layers) {
                const uint64_t lid = static_cast<uint64_t>(lc.layer);
                if (lc.layerLifecycleBatchCommandType == LayerLifecycleBatchCommandType::CREATE) {
                    composer_.ensure_layer(lid);
                } else if (lc.layerLifecycleBatchCommandType == LayerLifecycleBatchCommandType::DESTROY) {
                    (void)composer_.destroy_layer(lid);
                    continue;
                } else {
                    composer_.ensure_layer(lid);
                }
                if (lc.composition.has_value()) {
                    const Composition c = lc.composition->composition;
                    const auto mapped = (c == Composition::CLIENT)
                                            ? CompositionType::Client
                                            : CompositionType::Device;
                    (void)composer_.set_layer_composition(lid, mapped);
                }
            }

            if (cmd.clientTarget.has_value()) {
                const int32_t slot = cmd.clientTarget->buffer.slot;
                ColorBufferRef target{};
                bool have_target = false;
                if (cmd.clientTarget->buffer.handle.has_value()) {
                    native_handle_t* nh = ::android::makeFromAidl(*cmd.clientTarget->buffer.handle);
                    have_target = extract_gralloc_color_buffer(nh, target);
                    if (nh != nullptr) {
                        native_handle_close(nh);
                        native_handle_delete(nh);
                    }
                    if (have_target && slot >= 0) {
                        client_target_slots_[slot] = target;
                    }
                } else if (slot >= 0) {
                    if (auto sit = client_target_slots_.find(slot); sit != client_target_slots_.end()) {
                        target = sit->second;
                        have_target = target.valid();
                    }
                }
                if (have_target) {
                    (void)composer_.set_client_target(target);
                }
            }

            if (cmd.presentOrValidateDisplay) {
                const auto changed = composer_.validate_display();
                if (!changed.empty() || !composer_.has_client_target()) {
                    if (!changed.empty()) {
                        ChangedCompositionTypes payload{};
                        payload.display = cmd.display;
                        for (const auto& ch : changed) {
                            ChangedCompositionLayer cl{};
                            cl.layer = static_cast<int64_t>(ch.layer_id);
                            cl.composition = Composition::CLIENT;
                            payload.layers.push_back(cl);
                        }
                        out_results->push_back(
                            CommandResultPayload::make<CommandResultPayload::Tag::changedCompositionTypes>(payload));
                    }
                    PresentOrValidate pov{};
                    pov.display = cmd.display;
                    pov.result = PresentOrValidate::Result::Validated;
                    out_results->push_back(
                        CommandResultPayload::make<CommandResultPayload::Tag::presentOrValidateResult>(pov));
                } else {
                    uint64_t sync_fence = 0ULL;
                    (void)composer_.present_display(sync_fence);
                    // PresentFence::fence is non-@nullable in HWC3 AIDL; omit when already
                    // synchronously presented (matches AOSP ComposerServiceWriter::setPresentFence).
                    PresentOrValidate pov{};
                    pov.display = cmd.display;
                    pov.result = PresentOrValidate::Result::Presented;
                    out_results->push_back(
                        CommandResultPayload::make<CommandResultPayload::Tag::presentOrValidateResult>(pov));
                }
                continue;
            }

            if (cmd.validateDisplay) {
                const auto changed = composer_.validate_display();
                if (!changed.empty()) {
                    ChangedCompositionTypes payload{};
                    payload.display = cmd.display;
                    for (const auto& ch : changed) {
                        ChangedCompositionLayer cl{};
                        cl.layer = static_cast<int64_t>(ch.layer_id);
                        cl.composition = Composition::CLIENT;
                        payload.layers.push_back(cl);
                    }
                    out_results->push_back(
                        CommandResultPayload::make<CommandResultPayload::Tag::changedCompositionTypes>(payload));
                }
            }
            if (cmd.presentDisplay) {
                uint64_t sync_fence = 0ULL;
                (void)composer_.present_display(sync_fence);
                // PresentFence::fence is non-@nullable in HWC3 AIDL; omit when already signaled.
            }
        }
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus getActiveConfig(int64_t, int32_t* out_cfg) override {
        *out_cfg = 0;
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus getColorModes(int64_t, std::vector<ColorMode>* out_modes) override {
        out_modes->assign(1u, ColorMode::NATIVE);
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus getDataspaceSaturationMatrix(common::Dataspace, std::vector<float>* out_mat) override {
        *out_mat = {
            1.0f, 0.0f, 0.0f, 0.0f,
            0.0f, 1.0f, 0.0f, 0.0f,
            0.0f, 0.0f, 1.0f, 0.0f,
            0.0f, 0.0f, 0.0f, 1.0f,
        };
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus getDisplayAttribute(
        int64_t, int32_t, DisplayAttribute attr, int32_t* out_val) override {
        switch (attr) {
            case DisplayAttribute::WIDTH:
                *out_val = static_cast<int32_t>(composer_.width());
                return ndk::ScopedAStatus::ok();
            case DisplayAttribute::HEIGHT:
                *out_val = static_cast<int32_t>(composer_.height());
                return ndk::ScopedAStatus::ok();
            case DisplayAttribute::VSYNC_PERIOD:
                *out_val = static_cast<int32_t>(composer_.vsync_period_ns());
                return ndk::ScopedAStatus::ok();
            case DisplayAttribute::DPI_X:
            case DisplayAttribute::DPI_Y:
                *out_val = static_cast<int32_t>(composer_.dpi() * 1000u);
                return ndk::ScopedAStatus::ok();
            case DisplayAttribute::CONFIG_GROUP:
                *out_val = 0;
                return ndk::ScopedAStatus::ok();
            default:
                return unsupported();
        }
    }

    ndk::ScopedAStatus getDisplayCapabilities(int64_t, std::vector<DisplayCapability>* out_caps) override {
        out_caps->clear();
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus getDisplayConfigs(int64_t, std::vector<int32_t>* out_cfgs) override {
        out_cfgs->assign(1u, 0);
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus getDisplayConnectionType(int64_t, DisplayConnectionType* out_type) override {
        *out_type = DisplayConnectionType::INTERNAL;
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus getDisplayIdentificationData(int64_t, DisplayIdentification*) override {
        return unsupported();
    }

    ndk::ScopedAStatus getDisplayName(int64_t, std::string* out_name) override {
        *out_name = "QivPlayer Display";
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus getDisplayVsyncPeriod(int64_t, int32_t* out_period) override {
        *out_period = static_cast<int32_t>(composer_.vsync_period_ns());
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus getDisplayedContentSample(int64_t, int64_t, int64_t, DisplayContentSample*) override {
        return unsupported();
    }

    ndk::ScopedAStatus getDisplayedContentSamplingAttributes(
        int64_t, DisplayContentSamplingAttributes*) override {
        return unsupported();
    }

    ndk::ScopedAStatus getDisplayPhysicalOrientation(int64_t, common::Transform* out_transform) override {
        *out_transform = common::Transform::NONE;
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus getHdrCapabilities(int64_t, HdrCapabilities* out_caps) override {
        out_caps->types.clear();
        out_caps->maxLuminance = 0.0f;
        out_caps->maxAverageLuminance = 0.0f;
        out_caps->minLuminance = 0.0f;
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus getMaxVirtualDisplayCount(int32_t* out_cnt) override {
        *out_cnt = 0;
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus getPerFrameMetadataKeys(int64_t, std::vector<PerFrameMetadataKey>* out_keys) override {
        out_keys->clear();
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus getReadbackBufferAttributes(int64_t, ReadbackBufferAttributes*) override {
        return unsupported();
    }

    ndk::ScopedAStatus getReadbackBufferFence(int64_t, ndk::ScopedFileDescriptor*) override {
        return unsupported();
    }

    ndk::ScopedAStatus getRenderIntents(int64_t, ColorMode, std::vector<RenderIntent>* out_intents) override {
        out_intents->assign(1u, RenderIntent::COLORIMETRIC);
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus getSupportedContentTypes(int64_t, std::vector<ContentType>* out_types) override {
        out_types->clear();
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus getDisplayDecorationSupport(
        int64_t, std::optional<common::DisplayDecorationSupport>* out_sup) override {
        out_sup->reset();
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus registerCallback(const std::shared_ptr<IComposerCallback>& cb) override {
        {
            std::lock_guard lock(mu_);
            callback_ = cb;
        }
        if (cb != nullptr) {
            cb->onHotplug(kPrimaryDisplayId, true);
        }
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus setActiveConfig(int64_t, int32_t) override {
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus setActiveConfigWithConstraints(
        int64_t, int32_t, const VsyncPeriodChangeConstraints&, VsyncPeriodChangeTimeline* out_tl) override {
        out_tl->newVsyncAppliedTimeNanos = 0;
        out_tl->refreshRequired = false;
        out_tl->refreshTimeNanos = 0;
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus setBootDisplayConfig(int64_t, int32_t) override {
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus clearBootDisplayConfig(int64_t) override {
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus getPreferredBootDisplayConfig(int64_t, int32_t* out_cfg) override {
        *out_cfg = 0;
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus setAutoLowLatencyMode(int64_t, bool) override {
        return unsupported();
    }

    ndk::ScopedAStatus setClientTargetSlotCount(int64_t, int32_t) override {
        std::lock_guard lock(mu_);
        client_target_slots_.clear();
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus setColorMode(int64_t, ColorMode, RenderIntent) override {
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus setContentType(int64_t, ContentType) override {
        return unsupported();
    }

    ndk::ScopedAStatus setDisplayedContentSamplingEnabled(
        int64_t, bool, FormatColorComponent, int64_t) override {
        return unsupported();
    }

    ndk::ScopedAStatus setPowerMode(int64_t, PowerMode) override {
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus setReadbackBuffer(
        int64_t, const aidl::android::hardware::common::NativeHandle&, const ndk::ScopedFileDescriptor&) override {
        return unsupported();
    }

    ndk::ScopedAStatus setVsyncEnabled(int64_t, bool enabled) override {
        {
            std::lock_guard lock(vsync_mu_);
            vsync_enabled_ = enabled;
            if (enabled && !vsync_running_) {
                vsync_running_ = true;
                vsync_thread_ = std::thread([this]() { run_vsync_loop(); });
            }
        }
        vsync_cv_.notify_one();
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus setIdleTimerEnabled(int64_t, int32_t) override {
        return unsupported();
    }

    ndk::ScopedAStatus getOverlaySupport(OverlayProperties* out_props) override {
        out_props->combinations.clear();
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus getHdrConversionCapabilities(
        std::vector<common::HdrConversionCapability>* out_caps) override {
        out_caps->clear();
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus setHdrConversionStrategy(
        const common::HdrConversionStrategy&, common::Hdr* out_hdr) override {
        *out_hdr = common::Hdr::INVALID;
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus setRefreshRateChangedCallbackDebugEnabled(int64_t, bool) override {
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus getDisplayConfigurations(
        int64_t, int32_t, std::vector<DisplayConfiguration>* out_cfgs) override {
        DisplayConfiguration cfg{};
        cfg.configId = 0;
        cfg.width = static_cast<int32_t>(composer_.width());
        cfg.height = static_cast<int32_t>(composer_.height());
        cfg.vsyncPeriod = static_cast<int32_t>(composer_.vsync_period_ns());
        cfg.configGroup = 0;
        DisplayConfiguration::Dpi dpi{};
        dpi.x = static_cast<float>(composer_.dpi());
        dpi.y = static_cast<float>(composer_.dpi());
        cfg.dpi = dpi;
        out_cfgs->assign(1u, cfg);
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus notifyExpectedPresent(
        int64_t, const ClockMonotonicTimestamp&, int32_t) override {
        return ndk::ScopedAStatus::ok();
    }

private:
    void stop_vsync_thread() {
        {
            std::lock_guard lock(vsync_mu_);
            vsync_stop_ = true;
            vsync_enabled_ = false;
        }
        vsync_cv_.notify_all();
        if (vsync_thread_.joinable()) {
            vsync_thread_.join();
        }
    }

    void run_vsync_loop() {
        const uint64_t period = composer_.vsync_period_ns();
        const auto origin = std::chrono::steady_clock::now().time_since_epoch();
        const uint64_t origin_ns = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(origin).count());
        while (true) {
            {
                std::unique_lock lock(vsync_mu_);
                vsync_cv_.wait(lock, [this]() { return vsync_stop_ || vsync_enabled_; });
                if (vsync_stop_) {
                    return;
                }
            }
            const uint64_t now_ns = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count());
            const uint64_t next_ns = next_vsync_deadline_ns(origin_ns, now_ns, period);
            if (next_ns > now_ns) {
                std::unique_lock lock(vsync_mu_);
                (void)vsync_cv_.wait_for(
                    lock,
                    std::chrono::nanoseconds(next_ns - now_ns),
                    [this]() { return vsync_stop_ || !vsync_enabled_; });
                if (vsync_stop_) {
                    return;
                }
                if (!vsync_enabled_) {
                    continue;
                }
            }
            std::shared_ptr<IComposerCallback> cb;
            {
                std::lock_guard lock(mu_);
                cb = callback_;
            }
            if (cb != nullptr) {
                cb->onVsync(kPrimaryDisplayId, static_cast<int64_t>(next_ns), static_cast<int32_t>(period));
            }
        }
    }

    std::mutex mu_;
    QivHwc3Composer composer_;
    std::unordered_map<int32_t, ColorBufferRef> client_target_slots_;
    std::shared_ptr<IComposerCallback> callback_;
    std::mutex vsync_mu_;
    std::condition_variable vsync_cv_;
    bool vsync_enabled_ = false;
    bool vsync_running_ = false;
    bool vsync_stop_ = false;
    std::thread vsync_thread_;
};

class QivComposer final : public BnComposer {
public:
    ndk::ScopedAStatus createClient(std::shared_ptr<IComposerClient>* out_client) override {
        *out_client = ndk::SharedRefBase::make<QivComposerClient>();
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus getCapabilities(std::vector<Capability>* out_caps) override {
        out_caps->clear();
        return ndk::ScopedAStatus::ok();
    }
};

} // namespace

} // namespace qiv::hwc3

int main() {
    ABinderProcess_setThreadPoolMaxThreadCount(4);
    auto service = ndk::SharedRefBase::make<qiv::hwc3::QivComposer>();
    const std::string instance = std::string(
        aidl::android::hardware::graphics::composer3::IComposer::descriptor) + "/default";
    const binder_status_t status = AServiceManager_addService(service->asBinder().get(), instance.c_str());
    if (status != STATUS_OK) {
        ALOGE("QivComposer3: failed to register service %s (%d)", instance.c_str(), status);
        return 1;
    }
    ABinderProcess_joinThreadPool();
    return 0;
}

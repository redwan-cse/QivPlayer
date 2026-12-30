// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Minimal Android 16 AIDL Hardware Composer 3 (composer3-service.qiv) daemon entrypoint.
// Forces CLIENT composition and presents SurfaceFlinger's client target zero-copy via rcPostColorBuffer.

#include "composer.hpp"

#include <qiv/abi/qiv_asg_abi.h>

#include <aidl/android/hardware/graphics/composer3/BnComposer.h>
#include <aidl/android/hardware/graphics/composer3/BnComposerClient.h>
#include <aidlcommonsupport/NativeHandle.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>
#include <cutils/properties.h>
#include <fcntl.h>
#include <log/log.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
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
        : composer_(read_boot_display_config(), make_asg_composer_callbacks()),
          vsync_period_ns_atomic_(composer_.vsync_period_ns()) {}

    ~QivComposerClient() override {
        stop_vsync_thread();
        if (vblank_fd_ >= 0) {
            close(vblank_fd_);
            vblank_fd_ = -1;
        }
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
                    int fence_fd = -1;
                    const bool presented = composer_.present_display(fence_fd);
                    PresentOrValidate pov{};
                    pov.display = cmd.display;
                    pov.result = PresentOrValidate::Result::Presented;
                    out_results->push_back(
                        CommandResultPayload::make<CommandResultPayload::Tag::presentOrValidateResult>(pov));
                    if (presented && fence_fd >= 0) {
                        PresentFence pf{};
                        pf.display = cmd.display;
                        pf.fence = ndk::ScopedFileDescriptor(fence_fd);
                        out_results->push_back(
                            CommandResultPayload::make<CommandResultPayload::Tag::presentFence>(std::move(pf)));
                    } else if (fence_fd >= 0) {
                        ::close(fence_fd);
                    }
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
                int fence_fd = -1;
                const bool presented = composer_.present_display(fence_fd);
                if (presented && fence_fd >= 0) {
                    PresentFence pf{};
                    pf.display = cmd.display;
                    pf.fence = ndk::ScopedFileDescriptor(fence_fd);
                    out_results->push_back(
                        CommandResultPayload::make<CommandResultPayload::Tag::presentFence>(std::move(pf)));
                } else if (fence_fd >= 0) {
                    ::close(fence_fd);
                }
            }
        }
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus getActiveConfig(int64_t, int32_t* out_cfg) override {
        std::lock_guard lock(mu_);
        *out_cfg = composer_.active_config_id();
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus getColorModes(int64_t, std::vector<ColorMode>* out_modes) override {
        *out_modes = {ColorMode::NATIVE, ColorMode::SRGB};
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
        int64_t, int32_t config, DisplayAttribute attr, int32_t* out_val) override {
        std::lock_guard lock(mu_);
        const HwcDisplayMode* mode = composer_.find_mode(config);
        if (mode == nullptr) {
            return ndk::ScopedAStatus::fromServiceSpecificError(IComposerClient::EX_BAD_CONFIG);
        }
        switch (attr) {
            case DisplayAttribute::WIDTH:
                *out_val = static_cast<int32_t>(mode->width);
                return ndk::ScopedAStatus::ok();
            case DisplayAttribute::HEIGHT:
                *out_val = static_cast<int32_t>(mode->height);
                return ndk::ScopedAStatus::ok();
            case DisplayAttribute::VSYNC_PERIOD:
                *out_val = static_cast<int32_t>(mode->vsync_period_ns);
                return ndk::ScopedAStatus::ok();
            case DisplayAttribute::DPI_X:
            case DisplayAttribute::DPI_Y:
                *out_val = static_cast<int32_t>(mode->dpi * 1000u);
                return ndk::ScopedAStatus::ok();
            case DisplayAttribute::CONFIG_GROUP:
                *out_val = mode->config_group;
                return ndk::ScopedAStatus::ok();
            default:
                return unsupported();
        }
    }

    ndk::ScopedAStatus getDisplayCapabilities(int64_t, std::vector<DisplayCapability>* out_caps) override {
        // CLIENT composition routes color transforms through SurfaceFlinger RenderEngine.
        out_caps->clear();
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus getDisplayConfigs(int64_t, std::vector<int32_t>* out_cfgs) override {
        std::lock_guard lock(mu_);
        out_cfgs->clear();
        out_cfgs->reserve(composer_.modes().size());
        for (const auto& m : composer_.modes()) {
            out_cfgs->push_back(m.config_id);
        }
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
        std::lock_guard lock(mu_);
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
        // Both configGroup 0 (W x H) and configGroup 1 (H x W) present native upright buffers.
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

    ndk::ScopedAStatus getRenderIntents(int64_t, ColorMode mode, std::vector<RenderIntent>* out_intents) override {
        if (mode != ColorMode::NATIVE && mode != ColorMode::SRGB) {
            return ndk::ScopedAStatus::fromServiceSpecificError(IComposerClient::EX_UNSUPPORTED);
        }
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

    ndk::ScopedAStatus setActiveConfig(int64_t, int32_t config) override {
        uint64_t new_period = 0ULL;
        {
            std::lock_guard lock(mu_);
            if (!composer_.set_active_config(config)) {
                return ndk::ScopedAStatus::fromServiceSpecificError(IComposerClient::EX_BAD_CONFIG);
            }
            new_period = composer_.vsync_period_ns();
        }
        update_vsync_period(new_period);
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus setActiveConfigWithConstraints(
        int64_t, int32_t config, const VsyncPeriodChangeConstraints& constraints,
        VsyncPeriodChangeTimeline* out_tl) override {
        uint64_t new_period = 0ULL;
        bool need_refresh = false;
        std::shared_ptr<IComposerCallback> cb;
        {
            std::lock_guard lock(mu_);
            if (composer_.find_mode(config) == nullptr) {
                return ndk::ScopedAStatus::fromServiceSpecificError(IComposerClient::EX_BAD_CONFIG);
            }
            need_refresh = composer_.requires_refresh_for_switch(config);
            if (!composer_.set_active_config(config)) {
                return ndk::ScopedAStatus::fromServiceSpecificError(IComposerClient::EX_BAD_CONFIG);
            }
            new_period = composer_.vsync_period_ns();
            cb = callback_;
        }
        update_vsync_period(new_period);
        const int64_t now_ns = static_cast<int64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count());
        const int64_t applied_ns = std::max(now_ns, constraints.desiredTimeNanos);
        out_tl->newVsyncAppliedTimeNanos = applied_ns;
        out_tl->refreshRequired = need_refresh;
        out_tl->refreshTimeNanos = need_refresh ? applied_ns : 0;
        if (cb != nullptr) {
            cb->onVsyncPeriodTimingChanged(kPrimaryDisplayId, *out_tl);
        }
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus setBootDisplayConfig(int64_t, int32_t config) override {
        std::lock_guard lock(mu_);
        if (composer_.find_mode(config) == nullptr) {
            return ndk::ScopedAStatus::fromServiceSpecificError(IComposerClient::EX_BAD_CONFIG);
        }
        boot_config_override_ = config;
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus clearBootDisplayConfig(int64_t) override {
        std::lock_guard lock(mu_);
        boot_config_override_ = -1;
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus getPreferredBootDisplayConfig(int64_t, int32_t* out_cfg) override {
        std::lock_guard lock(mu_);
        *out_cfg = (boot_config_override_ >= 0) ? boot_config_override_ : composer_.preferred_boot_config_id();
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

    ndk::ScopedAStatus setColorMode(int64_t, ColorMode mode, RenderIntent intent) override {
        if ((mode != ColorMode::NATIVE && mode != ColorMode::SRGB) ||
            intent != RenderIntent::COLORIMETRIC) {
            return ndk::ScopedAStatus::fromServiceSpecificError(IComposerClient::EX_UNSUPPORTED);
        }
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
        std::lock_guard lock(mu_);
        out_cfgs->clear();
        out_cfgs->reserve(composer_.modes().size());
        for (const auto& m : composer_.modes()) {
            DisplayConfiguration cfg{};
            cfg.configId = m.config_id;
            cfg.width = static_cast<int32_t>(m.width);
            cfg.height = static_cast<int32_t>(m.height);
            cfg.vsyncPeriod = static_cast<int32_t>(m.vsync_period_ns);
            cfg.configGroup = m.config_group;
            DisplayConfiguration::Dpi dpi{};
            dpi.x = static_cast<float>(m.dpi);
            dpi.y = static_cast<float>(m.dpi);
            cfg.dpi = dpi;
            out_cfgs->push_back(cfg);
        }
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus notifyExpectedPresent(
        int64_t, const ClockMonotonicTimestamp&, int32_t) override {
        return ndk::ScopedAStatus::ok();
    }

private:
    void update_vsync_period(uint64_t new_period_ns) {
        {
            std::lock_guard lock(vsync_mu_);
            vsync_period_ns_atomic_.store(new_period_ns, std::memory_order_release);
            ++vsync_generation_;
        }
        vsync_cv_.notify_one();
    }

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
        const auto origin = std::chrono::steady_clock::now().time_since_epoch();
        const uint64_t origin_ns = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(origin).count());
        uint64_t last_vblank_count = 0ULL;
        uint64_t anchor_guest_ns = 0ULL;
        uint64_t anchor_host_ns = 0ULL;
        bool has_anchor = false;

        while (true) {
            uint64_t gen_before = 0ULL;
            {
                std::unique_lock lock(vsync_mu_);
                vsync_cv_.wait(lock, [this]() { return vsync_stop_ || vsync_enabled_; });
                if (vsync_stop_) {
                    return;
                }
                gen_before = vsync_generation_;
            }
            const uint64_t period = vsync_period_ns_atomic_.load(std::memory_order_acquire);
            const uint64_t now_ns = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count());

            uint64_t host_phase_ns = 0ULL;
            uint64_t host_period_ns = 0ULL;
            uint32_t host_target_hz = 0u;
            if (vblank_fd_ < 0 && !vblank_open_attempted_) {
                vblank_open_attempted_ = true;
                vblank_fd_ = open("/dev/qiv_asg", O_RDONLY | O_CLOEXEC);
            }
            if (vblank_fd_ >= 0) {
                QivAsgVblankTelemetry vb{};
                if (ioctl(vblank_fd_, QIV_ASG_IOCTL_GET_VBLANK, &vb) == 0 &&
                    (vb.flags & QIV_ASG_VBLANK_FLAG_VALID) != 0u) {
                    host_period_ns = vb.host_period_ns;
                    host_target_hz = vb.target_refresh_hz;
                    if (vb.host_qpc_now_ns > 0ULL) {
                        if (!has_anchor || vb.host_vblank_count != last_vblank_count) {
                            last_vblank_count = vb.host_vblank_count;
                            anchor_guest_ns = now_ns;
                            anchor_host_ns = vb.host_qpc_now_ns;
                            has_anchor = true;
                        }
                        if (vb.host_vblank_ns >= anchor_host_ns) {
                            const uint64_t lead = vb.host_vblank_ns - anchor_host_ns;
                            host_phase_ns = (lead <= UINT64_MAX - anchor_guest_ns)
                                                ? (anchor_guest_ns + lead)
                                                : anchor_guest_ns;
                        } else {
                            const uint64_t lag = anchor_host_ns - vb.host_vblank_ns;
                            host_phase_ns = (anchor_guest_ns >= lag) ? (anchor_guest_ns - lag) : 0ULL;
                        }
                    } else {
                        host_phase_ns = vb.host_vblank_ns;
                    }
                }
            }

            const uint64_t next_ns = align_vsync_deadline_ns(
                origin_ns, now_ns, period, host_phase_ns, host_period_ns, host_target_hz);
            if (next_ns > now_ns) {
                std::unique_lock lock(vsync_mu_);
                (void)vsync_cv_.wait_for(
                    lock,
                    std::chrono::nanoseconds(next_ns - now_ns),
                    [this, gen_before]() {
                        return vsync_stop_ || !vsync_enabled_ || vsync_generation_ != gen_before;
                    });
                if (vsync_stop_) {
                    return;
                }
                if (!vsync_enabled_ || vsync_generation_ != gen_before) {
                    continue;
                }
            }
            std::shared_ptr<IComposerCallback> cb;
            {
                std::lock_guard lock(mu_);
                cb = callback_;
            }
            if (cb != nullptr) {
                // Always report the active display mode's nominal period to SurfaceFlinger so
                // VSyncReactor::periodConfirmed() succeeds on mode switches even during IDLE_CAP;
                // align_vsync_deadline_ns snaps stretched wakeups to exact integer multiples of
                // `period` so VSyncPredictor observes zero synthetic phase drift.
                cb->onVsync(kPrimaryDisplayId, static_cast<int64_t>(next_ns), static_cast<int32_t>(period));
            }
        }
    }

    std::mutex mu_;
    QivHwc3Composer composer_;
    int32_t boot_config_override_ = -1;
    std::unordered_map<int32_t, ColorBufferRef> client_target_slots_;
    std::shared_ptr<IComposerCallback> callback_;
    std::mutex vsync_mu_;
    std::condition_variable vsync_cv_;
    std::atomic<uint64_t> vsync_period_ns_atomic_{16'666'666ULL};
    uint64_t vsync_generation_ = 0ULL;
    bool vsync_enabled_ = false;
    bool vsync_running_ = false;
    bool vsync_stop_ = false;
    int vblank_fd_ = -1;
    bool vblank_open_attempted_ = false;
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
    // 0%-CPU kernel waitqueue watcher for host GPU worker crash recovery (Phase 7B.6A):
    // when qiv_gpu_worker.exe crashes and restarts, QivAsgDevice::fail_all_active_contexts()
    // increments sync_reset_epoch and raises an IRQ. Exiting cleanly triggers Android init's
    // `onrestart restart surfaceflinger` so the entire display stack rebinds to the new GPU
    // worker with fresh Gralloc ColorBuffers and EGL contexts without rebooting the VM.
    std::thread([]() {
        const int fd = ::open("/dev/qiv_asg", O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
            return;
        }
        uint32_t epoch = QIV_ASG_RESET_EPOCH_QUERY;
        if (::ioctl(fd, QIV_ASG_IOCTL_WAIT_RESET, &epoch) != 0) {
            ::close(fd);
            return;
        }
        for (;;) {
            uint32_t next_epoch = epoch;
            if (::ioctl(fd, QIV_ASG_IOCTL_WAIT_RESET, &next_epoch) == 0) {
                if (next_epoch != epoch) {
                    ALOGW("QivComposer3: host GPU worker reset (epoch %u -> %u); restarting composer3 + SurfaceFlinger",
                          epoch, next_epoch);
                    ::close(fd);
                    ::_exit(1);
                }
            } else if (errno != EINTR) {
                break;
            }
        }
        ::close(fd);
    }).detach();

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

// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Minimal Android AIDL Hardware Composer 3 (composer3-service.qiv) daemon entrypoint.
// Forces CLIENT composition and presents SurfaceFlinger's client target zero-copy via rcPostColorBuffer.

#include "composer.hpp"

#include <aidl/android/hardware/graphics/composer3/BnComposer.h>
#include <aidl/android/hardware/graphics/composer3/BnComposerClient.h>
#include <aidlcommonsupport/NativeHandle.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>
#include <log/log.h>

#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace qiv::hwc3 {

ComposerCallbacks make_asg_composer_callbacks();
uint32_t extract_gralloc_host_handle(const native_handle_t* raw) noexcept;

namespace {

using namespace aidl::android::hardware::graphics::composer3;

constexpr int64_t kPrimaryDisplayId = 0;

class QivComposerClient final : public BnComposerClient {
public:
    QivComposerClient()
        : composer_(1280u, 720u, 60u, make_asg_composer_callbacks()) {}

    ~QivComposerClient() override {
        stop_vsync_thread();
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

    ndk::ScopedAStatus createLayer(int64_t, int32_t, int64_t* out_layer) override {
        std::lock_guard lock(mu_);
        *out_layer = static_cast<int64_t>(composer_.create_layer());
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus destroyLayer(int64_t, int64_t layer) override {
        std::lock_guard lock(mu_);
        (void)composer_.destroy_layer(static_cast<uint64_t>(layer));
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus getActiveConfig(int64_t, int32_t* out_cfg) override {
        *out_cfg = 0;
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus getDisplayConfigurations(
        int64_t,
        int32_t,
        std::vector<DisplayConfiguration>* out_cfgs) override {
        DisplayConfiguration cfg{};
        cfg.configId = 0;
        cfg.width = static_cast<int32_t>(composer_.width());
        cfg.height = static_cast<int32_t>(composer_.height());
        cfg.vsyncPeriod = static_cast<int32_t>(composer_.vsync_period_ns());
        out_cfgs->assign(1u, cfg);
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus setVsyncEnabled(int64_t, bool enabled) override {
        vsync_enabled_.store(enabled, std::memory_order_release);
        if (enabled && !vsync_running_.exchange(true)) {
            vsync_thread_ = std::thread([this]() { run_vsync_loop(); });
        }
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus executeCommands(
        const std::vector<DisplayCommand>& commands,
        std::vector<CommandResultPayload>* out_results) override {
        std::lock_guard lock(mu_);
        for (const auto& cmd : commands) {
            if (cmd.clientTarget.has_value() && cmd.clientTarget->buffer.handle.has_value()) {
                native_handle_t* nh = ::android::makeFromAidl(*cmd.clientTarget->buffer.handle);
                const uint32_t host_cb = extract_gralloc_host_handle(nh);
                if (nh != nullptr) {
                    native_handle_delete(nh);
                }
                if (host_cb != 0u) {
                    (void)composer_.set_client_target(host_cb);
                }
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
            if (cmd.presentDisplay || cmd.presentOrValidateDisplay) {
                uint64_t sync_fence = 0ULL;
                (void)composer_.present_display(sync_fence);
                PresentFence pf{};
                pf.display = cmd.display;
                out_results->push_back(
                    CommandResultPayload::make<CommandResultPayload::Tag::presentFence>(std::move(pf)));
            }
        }
        return ndk::ScopedAStatus::ok();
    }

private:
    void stop_vsync_thread() {
        vsync_stop_.store(true, std::memory_order_release);
        if (vsync_thread_.joinable()) {
            vsync_thread_.join();
        }
    }

    void run_vsync_loop() {
        const uint64_t period = composer_.vsync_period_ns();
        const auto origin = std::chrono::steady_clock::now().time_since_epoch();
        const uint64_t origin_ns = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(origin).count());
        while (!vsync_stop_.load(std::memory_order_acquire)) {
            const uint64_t now_ns = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count());
            const uint64_t next_ns = next_vsync_deadline_ns(origin_ns, now_ns, period);
            if (next_ns > now_ns) {
                std::this_thread::sleep_for(std::chrono::nanoseconds(next_ns - now_ns));
            }
            if (!vsync_enabled_.load(std::memory_order_acquire)) {
                continue;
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
    std::shared_ptr<IComposerCallback> callback_;
    std::atomic<bool> vsync_enabled_{false};
    std::atomic<bool> vsync_running_{false};
    std::atomic<bool> vsync_stop_{false};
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

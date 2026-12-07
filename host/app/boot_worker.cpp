// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "app/boot_worker.hpp"

#include <algorithm>
#include <utility>

namespace qiv::app {

const char* boot_stage_default_label(BootStage stage) noexcept {
    switch (stage) {
        case BootStage::Idle:
            return "Idle";
        case BootStage::PreparingInstance:
            return "Preparing Android 16 instance...";
        case BootStage::InitializingGraphics:
            return "Initializing Vulkan / ANGLE graphics...";
        case BootStage::StartingHypervisor:
            return "Starting WHPX hypervisor...";
        case BootStage::BootingAndroid:
            return "Booting Android 16...";
        case BootStage::Ready:
            return "Ready";
        case BootStage::Failed:
            return "Startup failed";
        case BootStage::Cancelled:
            return "Startup cancelled";
    }
    return "Starting...";
}

void BootProgressSink::update(
    BootStage stage,
    float progress,
    std::string stage_label,
    std::string detail_text) {
    owner_.set_stage(stage, progress, std::move(stage_label), std::move(detail_text));
}

BootWorkerBase::~BootWorkerBase() {
    cancel();
    join();
}

BootSnapshot BootWorkerBase::snapshot() const {
    std::lock_guard lock(mu_);
    return snap_;
}

void BootWorkerBase::cancel() noexcept {
    cancel_flag_.store(true, std::memory_order_release);
}

void BootWorkerBase::join() {
    if (worker_.joinable()) {
        worker_.join();
    }
}

void BootWorkerBase::set_stage(
    BootStage stage,
    float progress,
    std::string stage_label,
    std::string detail_text) {
    std::lock_guard lock(mu_);
    snap_.stage = stage;
    snap_.progress = std::clamp(progress, 0.0f, 1.0f);
    snap_.stage_label = stage_label.empty()
                            ? std::string(boot_stage_default_label(stage))
                            : std::move(stage_label);
    snap_.detail_text = std::move(detail_text);
}

void BootWorkerBase::finish_failed(std::string error_text) {
    std::lock_guard lock(mu_);
    snap_.stage = BootStage::Failed;
    snap_.stage_label = boot_stage_default_label(BootStage::Failed);
    snap_.error_text = std::move(error_text);
}

void BootWorkerBase::finish_cancelled() {
    std::lock_guard lock(mu_);
    snap_.stage = BootStage::Cancelled;
    snap_.stage_label = boot_stage_default_label(BootStage::Cancelled);
    snap_.error_text.clear();
}

void BootWorkerBase::finish_ready(BootStage ready_stage, float progress) {
    std::lock_guard lock(mu_);
    snap_.stage = ready_stage;
    snap_.progress = std::clamp(progress, 0.0f, 1.0f);
    snap_.stage_label = boot_stage_default_label(ready_stage);
    snap_.error_text.clear();
}

} // namespace qiv::app

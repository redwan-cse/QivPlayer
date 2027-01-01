// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include "devices/qiv_adb.hpp"
#include "devices/qiv_asg.hpp"
#include "devices/qiv_audio.hpp"
#include "devices/qiv_balloon.hpp"
#include "devices/qiv_blk.hpp"
#include "devices/qiv_camera.hpp"
#include "devices/qiv_gnss.hpp"
#include "devices/qiv_net.hpp"
#include "devices/qiv_touch.hpp"
#include "devices/qiv_video.hpp"
#include "vmm/vm.hpp"

#include <cstdint>
#include <expected>
#include <memory>
#include <string>
#include <vector>

namespace qiv::devices {

struct DeviceSetConfig {
    std::vector<QivBlkConfigOptions> blk_disks;
    bool enable_adb = false;
    uint16_t adb_port = QIV_ADB_DEFAULT_PORT;
    RenderSessionFactory asg_session_factory;
    IAsgExternalWorker* asg_external_worker = nullptr;
    bool enable_balloon = false;
    uint32_t balloon_min_committed_slabs = 4u;
    bool enable_touch = false;
    bool enable_audio = false;
    bool audio_enable_wasapi = true;
    bool audio_initial_muted = false;
    bool audio_enable_capture = true;
    std::string audio_output_endpoint_id = "default";
    std::string audio_input_endpoint_id = "default";
    bool enable_net = false;
    QivNetConfig net_cfg{};
    bool enable_camera = false;
    std::string camera_initial_source = "auto_webcam";
    std::string camera_initial_media_path;
    bool enable_gnss = false;
    QivGnssConfig gnss_cfg{};
    bool enable_video = false;
    IVideoCodecBackend* video_backend = nullptr;
};

// Owns paravirtualized host devices attached to a Vm's QivBus/SlabAllocator.
// MUST be stopped and destroyed BEFORE the Vm is destroyed.
class DeviceSet {
public:
    ~DeviceSet();

    DeviceSet(const DeviceSet&) = delete;
    DeviceSet& operator=(const DeviceSet&) = delete;
    DeviceSet(DeviceSet&&) = delete;
    DeviceSet& operator=(DeviceSet&&) = delete;

    [[nodiscard]] static std::expected<std::unique_ptr<DeviceSet>, std::string> create(
        qiv::vmm::Vm& vm,
        const DeviceSetConfig& cfg);

    [[nodiscard]] static std::expected<std::unique_ptr<DeviceSet>, std::string> attach_verified(
        qiv::vmm::Vm& vm,
        const DeviceSetConfig& cfg,
        std::vector<std::unique_ptr<QivBlkDevice>> verified_disks);

    void start();
    void stop();

    [[nodiscard]] size_t blk_count() const noexcept { return blk_devices_.size(); }
    [[nodiscard]] uint16_t adb_bound_port() const noexcept {
        return adb_bridge_ ? adb_bridge_->bound_port() : 0u;
    }
    [[nodiscard]] QivAdbBridge* adb_bridge() const noexcept { return adb_bridge_.get(); }
    [[nodiscard]] QivAsgDevice* asg_device() const noexcept { return asg_device_.get(); }
    [[nodiscard]] QivBalloonDevice* balloon_device() const noexcept { return balloon_device_.get(); }
    [[nodiscard]] QivTouchDevice* touch_device() const noexcept { return touch_device_.get(); }
    [[nodiscard]] QivAudioDevice* audio_device() const noexcept { return audio_device_.get(); }
    [[nodiscard]] QivNetDevice* net_device() const noexcept { return net_device_.get(); }
    [[nodiscard]] QivCameraDevice* camera_device() const noexcept { return camera_device_.get(); }
    [[nodiscard]] QivGnssDevice* gnss_device() const noexcept { return gnss_device_.get(); }
    [[nodiscard]] QivVideoDevice* video_device() const noexcept { return video_device_.get(); }

private:
    DeviceSet() = default;

    [[nodiscard]] std::expected<void, std::string> init_non_block_devices(
        qiv::vmm::Vm& vm,
        const DeviceSetConfig& cfg);

    std::vector<std::unique_ptr<QivBlkDevice>> blk_devices_;
    std::unique_ptr<QivAdbBridge> adb_bridge_;
    std::unique_ptr<QivAsgDevice> asg_device_;
    std::unique_ptr<QivBalloonDevice> balloon_device_;
    std::unique_ptr<QivTouchDevice> touch_device_;
    std::unique_ptr<QivAudioDevice> audio_device_;
    std::unique_ptr<QivNetDevice> net_device_;
    std::unique_ptr<QivCameraDevice> camera_device_;
    std::unique_ptr<QivGnssDevice> gnss_device_;
    std::unique_ptr<QivVideoDevice> video_device_;
};

// Enforces strict exception-safe teardown order (FOLLOW-UPS.md #18):
// Vm vCPU threads MUST request_stop() + join() BEFORE DeviceSet::stop(),
// ensuring no vCPU can exit into MMIO/QivBus while devices are tearing down.
struct VmBeforeDeviceSetGuard {
    qiv::vmm::Vm* vm = nullptr;
    DeviceSet* devices = nullptr;

    VmBeforeDeviceSetGuard() noexcept = default;
    VmBeforeDeviceSetGuard(qiv::vmm::Vm* v, DeviceSet* d) noexcept : vm(v), devices(d) {}
    VmBeforeDeviceSetGuard(const VmBeforeDeviceSetGuard&) = delete;
    VmBeforeDeviceSetGuard& operator=(const VmBeforeDeviceSetGuard&) = delete;
    ~VmBeforeDeviceSetGuard() { teardown(); }

    void teardown() noexcept {
        if (vm != nullptr) {
            vm->request_stop();
            vm->join();
            vm = nullptr;
        }
        if (devices != nullptr) {
            devices->stop();
            devices = nullptr;
        }
    }

    void dismiss() noexcept {
        vm = nullptr;
        devices = nullptr;
    }
};

} // namespace qiv::devices

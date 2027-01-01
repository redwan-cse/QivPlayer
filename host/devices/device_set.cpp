// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "devices/device_set.hpp"

namespace qiv::devices {

DeviceSet::~DeviceSet() {
    stop();
    video_device_.reset();
    gnss_device_.reset();
    camera_device_.reset();
    net_device_.reset();
    audio_device_.reset();
    touch_device_.reset();
    balloon_device_.reset();
    asg_device_.reset();
    adb_bridge_.reset();
    blk_devices_.clear();
}

std::expected<void, std::string> DeviceSet::init_non_block_devices(
    qiv::vmm::Vm& vm,
    const DeviceSetConfig& cfg) {
    if (cfg.enable_adb) {
        auto adb_res = QivAdbBridge::create(vm.qiv_bus(), {.port = cfg.adb_port});
        if (!adb_res.has_value()) {
            return std::unexpected(adb_res.error());
        }
        adb_bridge_ = std::move(*adb_res);
    }

    if (cfg.asg_external_worker != nullptr) {
        auto asg_res = QivAsgDevice::create_with_external_worker(
            vm.partition(), vm.qiv_bus(), cfg.asg_external_worker);
        if (!asg_res.has_value()) {
            return std::unexpected(asg_res.error());
        }
        asg_device_ = std::move(*asg_res);
    } else if (cfg.asg_session_factory) {
        auto asg_res = QivAsgDevice::create(vm.partition(), vm.qiv_bus(), cfg.asg_session_factory);
        if (!asg_res.has_value()) {
            return std::unexpected(asg_res.error());
        }
        asg_device_ = std::move(*asg_res);
    }

    if (cfg.enable_balloon) {
        QivBalloonConfig bcfg{};
        bcfg.min_committed_slabs = cfg.balloon_min_committed_slabs;
        auto bal_res = QivBalloonDevice::create(vm.qiv_bus(), vm.slabs(), bcfg);
        if (!bal_res.has_value()) {
            return std::unexpected(bal_res.error());
        }
        balloon_device_ = std::move(*bal_res);
    }

    if (cfg.enable_touch) {
        auto touch_res = QivTouchDevice::create(vm.qiv_bus());
        if (!touch_res.has_value()) {
            return std::unexpected(touch_res.error());
        }
        touch_device_ = std::move(*touch_res);
    }

    if (cfg.enable_audio) {
        QivAudioConfig acfg{};
        acfg.enable_wasapi = cfg.audio_enable_wasapi;
        acfg.initial_muted = cfg.audio_initial_muted;
        acfg.enable_capture = cfg.audio_enable_capture;
        acfg.output_endpoint_id = cfg.audio_output_endpoint_id;
        acfg.input_endpoint_id = cfg.audio_input_endpoint_id;
        auto aud_res = QivAudioDevice::create(vm.qiv_bus(), acfg);
        if (!aud_res.has_value()) {
            return std::unexpected(aud_res.error());
        }
        audio_device_ = std::move(*aud_res);
    }

    if (cfg.enable_net) {
        auto net_res = QivNetDevice::create(vm.qiv_bus(), cfg.net_cfg);
        if (!net_res.has_value()) {
            return std::unexpected(net_res.error());
        }
        net_device_ = std::move(*net_res);
    }

    if (cfg.enable_camera) {
        QivCameraConfig ccfg{};
        ccfg.initial_source = cfg.camera_initial_source;
        ccfg.initial_media_path = cfg.camera_initial_media_path;
        auto cam_res = QivCameraDevice::create(vm.qiv_bus(), ccfg);
        if (!cam_res.has_value()) {
            return std::unexpected(cam_res.error());
        }
        camera_device_ = std::move(*cam_res);
    }

    if (cfg.enable_gnss) {
        auto gnss_res = QivGnssDevice::create(vm.qiv_bus(), cfg.gnss_cfg);
        if (!gnss_res.has_value()) {
            return std::unexpected(gnss_res.error());
        }
        gnss_device_ = std::move(*gnss_res);
    }

    if (cfg.enable_video) {
        auto vid_res = QivVideoDevice::create(vm.qiv_bus(), vm.slabs(), cfg.video_backend);
        if (!vid_res.has_value()) {
            return std::unexpected(vid_res.error());
        }
        video_device_ = std::move(*vid_res);
    }

    return {};
}

std::expected<std::unique_ptr<DeviceSet>, std::string> DeviceSet::create(
    qiv::vmm::Vm& vm,
    const DeviceSetConfig& cfg) {
    auto ds = std::unique_ptr<DeviceSet>(new DeviceSet());

    for (const auto& disk : cfg.blk_disks) {
        auto blk_res = QivBlkDevice::create(vm.qiv_bus(), vm.slabs(), disk);
        if (!blk_res.has_value()) {
            return std::unexpected(blk_res.error());
        }
        ds->blk_devices_.push_back(std::move(*blk_res));
    }

    auto rest_res = ds->init_non_block_devices(vm, cfg);
    if (!rest_res.has_value()) {
        return std::unexpected(rest_res.error());
    }

    return ds;
}

std::expected<std::unique_ptr<DeviceSet>, std::string> DeviceSet::attach_verified(
    qiv::vmm::Vm& vm,
    const DeviceSetConfig& cfg,
    std::vector<std::unique_ptr<QivBlkDevice>> verified_disks) {
    if (!cfg.blk_disks.empty()) {
        return std::unexpected(
            "DeviceSet::attach_verified: cfg.blk_disks must be empty when attaching verified disks");
    }
    for (const auto& disk : verified_disks) {
        if (!disk) {
            return std::unexpected("DeviceSet::attach_verified: null QivBlkDevice in verified_disks");
        }
    }

    auto ds = std::unique_ptr<DeviceSet>(new DeviceSet());
    for (auto& disk : verified_disks) {
        auto attach_res = disk->attach(vm.qiv_bus(), vm.slabs());
        if (!attach_res.has_value()) {
            return std::unexpected(attach_res.error());
        }
        ds->blk_devices_.push_back(std::move(disk));
    }

    auto rest_res = ds->init_non_block_devices(vm, cfg);
    if (!rest_res.has_value()) {
        return std::unexpected(rest_res.error());
    }

    return ds;
}

void DeviceSet::start() {
    for (auto& blk : blk_devices_) {
        blk->start();
    }
    if (adb_bridge_) {
        adb_bridge_->start();
    }
    if (asg_device_) {
        asg_device_->start();
    }
    if (balloon_device_) {
        balloon_device_->start();
    }
    if (touch_device_) {
        touch_device_->start();
    }
    if (audio_device_) {
        audio_device_->start();
    }
    if (net_device_) {
        net_device_->start();
    }
    if (camera_device_) {
        camera_device_->start();
    }
    if (gnss_device_) {
        gnss_device_->start();
    }
    if (video_device_) {
        video_device_->start();
    }
}

void DeviceSet::stop() {
    if (video_device_) {
        video_device_->stop();
    }
    if (gnss_device_) {
        gnss_device_->stop();
    }
    if (camera_device_) {
        camera_device_->stop();
    }
    if (net_device_) {
        net_device_->stop();
    }
    if (audio_device_) {
        audio_device_->stop();
    }
    if (touch_device_) {
        touch_device_->stop();
    }
    if (balloon_device_) {
        balloon_device_->stop();
    }
    if (asg_device_) {
        asg_device_->stop();
    }
    if (adb_bridge_) {
        adb_bridge_->stop();
    }
    for (auto& blk : blk_devices_) {
        blk->stop();
    }
}

} // namespace qiv::devices

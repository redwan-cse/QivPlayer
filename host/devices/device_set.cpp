// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "devices/device_set.hpp"

namespace qiv::devices {

DeviceSet::~DeviceSet() {
    stop();
    touch_device_.reset();
    balloon_device_.reset();
    asg_device_.reset();
    adb_bridge_.reset();
    blk_devices_.clear();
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

    if (cfg.enable_adb) {
        auto adb_res = QivAdbBridge::create(vm.qiv_bus(), {.port = cfg.adb_port});
        if (!adb_res.has_value()) {
            return std::unexpected(adb_res.error());
        }
        ds->adb_bridge_ = std::move(*adb_res);
    }

    if (cfg.asg_session_factory) {
        auto asg_res = QivAsgDevice::create(vm.partition(), vm.qiv_bus(), cfg.asg_session_factory);
        if (!asg_res.has_value()) {
            return std::unexpected(asg_res.error());
        }
        ds->asg_device_ = std::move(*asg_res);
    }

    if (cfg.enable_balloon) {
        QivBalloonConfig bcfg{};
        bcfg.min_committed_slabs = cfg.balloon_min_committed_slabs;
        auto bal_res = QivBalloonDevice::create(vm.qiv_bus(), vm.slabs(), bcfg);
        if (!bal_res.has_value()) {
            return std::unexpected(bal_res.error());
        }
        ds->balloon_device_ = std::move(*bal_res);
    }

    if (cfg.enable_touch) {
        auto touch_res = QivTouchDevice::create(vm.qiv_bus());
        if (!touch_res.has_value()) {
            return std::unexpected(touch_res.error());
        }
        ds->touch_device_ = std::move(*touch_res);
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
}

void DeviceSet::stop() {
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

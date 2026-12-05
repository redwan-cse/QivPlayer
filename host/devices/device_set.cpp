// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "devices/device_set.hpp"

namespace qiv::devices {

DeviceSet::~DeviceSet() {
    stop();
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
}

void DeviceSet::stop() {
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

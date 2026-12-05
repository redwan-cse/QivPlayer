// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include "devices/qiv_adb.hpp"
#include "devices/qiv_blk.hpp"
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

    void start();
    void stop();

    [[nodiscard]] size_t blk_count() const noexcept { return blk_devices_.size(); }
    [[nodiscard]] uint16_t adb_bound_port() const noexcept {
        return adb_bridge_ ? adb_bridge_->bound_port() : 0u;
    }

private:
    DeviceSet() = default;

    std::vector<std::unique_ptr<QivBlkDevice>> blk_devices_;
    std::unique_ptr<QivAdbBridge> adb_bridge_;
};

} // namespace qiv::devices

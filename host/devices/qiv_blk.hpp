// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <qiv/abi/qiv_blk_abi.h>
#include <qiv/abi/qiv_ring.h>
#include "vmm/qiv_bus.hpp"
#include "vmm/slab_allocator.hpp"

#include <Windows.h>

#include <atomic>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>

namespace qiv::devices {

struct QivBlkConfigOptions {
    std::filesystem::path image_path;
    bool read_only = false;
};

// Pure bounds/overflow/alignment validator for QIV_BLK_OP_DISCARD (Review Focus #5).
[[nodiscard]] QivBlkStatus validate_blk_discard_range(
    uint64_t sector,
    uint32_t length,
    uint64_t capacity_sectors,
    uint32_t max_seg_bytes,
    bool read_only,
    uint64_t& out_offset,
    uint64_t& out_end) noexcept;

class QivBlkDevice {
public:
    ~QivBlkDevice();

    QivBlkDevice(const QivBlkDevice&) = delete;
    QivBlkDevice& operator=(const QivBlkDevice&) = delete;
    QivBlkDevice(QivBlkDevice&&) = delete;
    QivBlkDevice& operator=(QivBlkDevice&&) = delete;

    [[nodiscard]] static std::expected<std::unique_ptr<QivBlkDevice>, std::string> create(
        qiv::vmm::QivBus& bus,
        qiv::vmm::SlabAllocator& slabs,
        const QivBlkConfigOptions& opts);

    void start();
    void stop();

    [[nodiscard]] uint64_t capacity_sectors() const noexcept { return capacity_sectors_; }
    [[nodiscard]] bool read_only() const noexcept { return read_only_; }
    [[nodiscard]] bool discard_enabled() const noexcept { return discard_enabled_; }
    [[nodiscard]] uint32_t slot() const noexcept { return alloc_.slot; }
    [[nodiscard]] uint32_t gsi() const noexcept { return alloc_.gsi; }
    [[nodiscard]] uint8_t* ring_host_ptr() const noexcept { return alloc_.ring_host_ptr; }
    [[nodiscard]] HANDLE doorbell_event() const noexcept { return alloc_.doorbell_event; }
    [[nodiscard]] bool is_failed() const noexcept {
        return failed_.load(std::memory_order_acquire);
    }

private:
    QivBlkDevice() = default;

    void doorbell_loop() noexcept;
    void io_entry() noexcept;
    void io_loop();
    void fail_device(const char* why) noexcept;

    qiv::vmm::QivBus* bus_ = nullptr;
    qiv::vmm::SlabAllocator* slabs_ = nullptr;
    qiv::vmm::QivBusAllocation alloc_{};

    HANDLE file_handle_ = INVALID_HANDLE_VALUE;
    HANDLE iocp_ = nullptr;
    HANDLE stop_event_ = nullptr;

    uint64_t capacity_sectors_ = 0;
    bool read_only_ = false;
    bool discard_enabled_ = false;

    std::atomic<bool> stop_flag_{false};
    std::atomic<bool> failed_{false};
    bool started_ = false;
    std::thread doorbell_thread_;
    std::thread io_thread_;
};

} // namespace qiv::devices

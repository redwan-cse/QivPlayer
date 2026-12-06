// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <qiv/abi/qiv_balloon_abi.h>
#include <qiv/abi/qiv_ring.h>
#include "vmm/qiv_bus.hpp"
#include "vmm/slab_allocator.hpp"

#include <Windows.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <expected>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>

namespace qiv::devices {

struct QivBalloonConfig {
    uint32_t min_committed_slabs = 4u; // Reserved baseline floor (4 x 64 MiB = 256 MiB)
};

struct QivBalloonStats {
    uint64_t guest_mem_total_kb = 0;
    uint64_t guest_mem_free_kb = 0;
    uint64_t guest_mem_avail_kb = 0;
    uint64_t guest_zram_used_kb = 0;
    uint32_t ballooned_slabs = 0;
};

// Host coordinator for the 64 MiB paravirtualized guest memory balloon (QIV_DEV_BALLOON).
// Coordinates with guest qiv_balloon.c (alloc_contig_range / free_contig_range) to execute
// zero-reference WHvUnmapGpaRange + VirtualFree(..., MEM_DECOMMIT) on full 64 MiB slabs.
class QivBalloonDevice {
public:
    ~QivBalloonDevice();

    QivBalloonDevice(const QivBalloonDevice&) = delete;
    QivBalloonDevice& operator=(const QivBalloonDevice&) = delete;
    QivBalloonDevice(QivBalloonDevice&&) = delete;
    QivBalloonDevice& operator=(QivBalloonDevice&&) = delete;

    [[nodiscard]] static std::expected<std::unique_ptr<QivBalloonDevice>, std::string> create(
        qiv::vmm::QivBus& bus,
        qiv::vmm::SlabAllocator& slabs,
        const QivBalloonConfig& cfg = {});

    void start();
    void stop();

    // Deflates a single committed 64 MiB slab and executes WHvUnmapGpaRange + MEM_DECOMMIT.
    // Automatically rolls back via INFLATE_SLAB if an active SlabLease blocks decommit.
    [[nodiscard]] std::expected<void, std::string> request_deflate_slab(
        uint32_t slab_index,
        uint32_t timeout_ms = 5000u);

    // Reclaims up to target_slabs from highest committed slabs while respecting min_committed_slabs.
    [[nodiscard]] std::expected<uint32_t, std::string> request_reclaim_slabs(
        uint32_t target_slabs,
        uint32_t timeout_ms = 5000u);

    // Commits a ballooned 64 MiB slab back into WHPX and returns it to the guest buddy allocator.
    [[nodiscard]] std::expected<void, std::string> request_inflate_slab(
        uint32_t slab_index,
        uint32_t timeout_ms = 5000u);

    [[nodiscard]] std::expected<uint32_t, std::string> request_inflate_all(
        uint32_t timeout_ms = 5000u);

    [[nodiscard]] std::expected<QivBalloonStats, std::string> query_guest_stats(
        uint32_t timeout_ms = 2000u);

    [[nodiscard]] uint32_t ballooned_slab_count() const noexcept;
    [[nodiscard]] bool is_guest_ready() const noexcept;
    [[nodiscard]] uint8_t* ring_host_ptr() const noexcept { return bus_alloc_.ring_host_ptr; }
    [[nodiscard]] uint8_t* aux_host_ptr() const noexcept { return bus_alloc_.aux_host_ptr; }
    [[nodiscard]] uint32_t doorbell_offset() const noexcept { return bus_alloc_.doorbell_offset; }

private:
    QivBalloonDevice() = default;

    void worker_loop() noexcept;

    enum class DeflateOutcome {
        Reclaimed,
        SkippedNotCommitted,
        FloorReached,
        SlabBusy,
        FatalError,
    };
    struct DeflateResult {
        DeflateOutcome outcome = DeflateOutcome::FatalError;
        std::string error;
    };

    [[nodiscard]] DeflateResult deflate_slab_locked(uint32_t slab_index, uint32_t timeout_ms);
    [[nodiscard]] std::expected<QivBalloonRsp, std::string> send_rpc(
        uint32_t opcode,
        uint32_t slab_index,
        uint64_t slab_gpa,
        uint32_t timeout_ms);

    qiv::vmm::QivBus* bus_ = nullptr;
    qiv::vmm::SlabAllocator* slabs_ = nullptr;
    qiv::vmm::QivBusAllocation bus_alloc_{};
    QivBalloonConfig cfg_{};

    QivBalloonControlPage* ctrl_ = nullptr;
    std::optional<qiv::abi::SpscRingView> h2g_ring_;
    std::optional<qiv::abi::SpscRingView> g2h_ring_;

    HANDLE stop_event_ = nullptr;
    std::atomic<bool> stop_flag_{false};
    std::thread worker_thread_;

    std::mutex rpc_mutex_; // Serializes host->guest requests & slab state transitions
    std::atomic<uint64_t> next_req_id_{1u};

    mutable std::mutex rsp_mutex_;
    std::condition_variable rsp_cv_;
    std::unordered_map<uint64_t, QivBalloonRsp> completed_rsps_;

    mutable std::mutex state_mutex_;
    std::unordered_set<uint32_t> ballooned_slabs_;
};

} // namespace qiv::devices

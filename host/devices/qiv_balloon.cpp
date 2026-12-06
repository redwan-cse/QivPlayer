// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "devices/qiv_balloon.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <span>
#include <vector>

namespace qiv::devices {

QivBalloonDevice::~QivBalloonDevice() {
    stop();
    if (stop_event_ != nullptr) {
        CloseHandle(stop_event_);
        stop_event_ = nullptr;
    }
}

std::expected<std::unique_ptr<QivBalloonDevice>, std::string> QivBalloonDevice::create(
    qiv::vmm::QivBus& bus,
    qiv::vmm::SlabAllocator& slabs,
    const QivBalloonConfig& cfg) {
    auto bus_res = bus.register_device(
        QIV_DEV_BALLOON,
        QIV_BALLOON_RING_TOTAL_SIZE,
        QIV_BALLOON_AUX_SIZE,
        0ULL);
    if (!bus_res.has_value()) {
        return std::unexpected(bus_res.error());
    }

    auto dev = std::unique_ptr<QivBalloonDevice>(new QivBalloonDevice());
    dev->bus_ = &bus;
    dev->slabs_ = &slabs;
    dev->bus_alloc_ = *bus_res;
    dev->cfg_ = cfg;
    if (dev->cfg_.min_committed_slabs < 1u) {
        dev->cfg_.min_committed_slabs = 1u;
    }

    dev->stop_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (dev->stop_event_ == nullptr) {
        return std::unexpected("QivBalloonDevice::create: CreateEventW(stop_event) failed");
    }

    constexpr size_t kRingBytes = sizeof(QivRingHeader) + QIV_BALLOON_RING_CAPACITY;
    if (!qiv::abi::SpscRingView::init(dev->bus_alloc_.ring_host_ptr + QIV_BALLOON_H2G_OFFSET, kRingBytes) ||
        !qiv::abi::SpscRingView::init(dev->bus_alloc_.ring_host_ptr + QIV_BALLOON_G2H_OFFSET, kRingBytes)) {
        return std::unexpected("QivBalloonDevice::create: failed initializing balloon SPSC rings");
    }

    auto h2g = qiv::abi::SpscRingView::attach(dev->bus_alloc_.ring_host_ptr + QIV_BALLOON_H2G_OFFSET, kRingBytes);
    auto g2h = qiv::abi::SpscRingView::attach(dev->bus_alloc_.ring_host_ptr + QIV_BALLOON_G2H_OFFSET, kRingBytes);
    if (!h2g.has_value() || !g2h.has_value()) {
        return std::unexpected("QivBalloonDevice::create: failed attaching balloon SPSC rings");
    }
    dev->h2g_ring_.emplace(*h2g);
    dev->g2h_ring_.emplace(*g2h);

    std::memset(dev->bus_alloc_.aux_host_ptr, 0, QIV_BALLOON_AUX_SIZE);
    dev->ctrl_ = reinterpret_cast<QivBalloonControlPage*>(dev->bus_alloc_.aux_host_ptr);
    dev->ctrl_->magic = QIV_BALLOON_MAGIC;
    dev->ctrl_->version = QIV_BALLOON_VERSION;
    dev->ctrl_->h2g_ring_offset = QIV_BALLOON_H2G_OFFSET;
    dev->ctrl_->h2g_ring_size = static_cast<uint32_t>(kRingBytes);
    dev->ctrl_->g2h_ring_offset = QIV_BALLOON_G2H_OFFSET;
    dev->ctrl_->g2h_ring_size = static_cast<uint32_t>(kRingBytes);
    dev->ctrl_->max_slabs = static_cast<uint32_t>(std::min<size_t>(slabs.slab_count(), QIV_BALLOON_MAX_SLABS));
    dev->ctrl_->slab_size = QIV_SLAB_SIZE;
    std::atomic_ref<uint32_t>(dev->ctrl_->host_ready).store(1u, std::memory_order_release);

    return dev;
}

void QivBalloonDevice::start() {
    if (worker_thread_.joinable()) {
        return;
    }
    stop_flag_.store(false, std::memory_order_release);
    ResetEvent(stop_event_);
    worker_thread_ = std::thread([this]() { worker_loop(); });
}

void QivBalloonDevice::stop() {
    stop_flag_.store(true, std::memory_order_release);
    if (stop_event_ != nullptr) {
        SetEvent(stop_event_);
    }
    {
        std::lock_guard lock(rsp_mutex_);
        rsp_cv_.notify_all();
    }
    if (worker_thread_.joinable()) {
        worker_thread_.join();
    }
}

bool QivBalloonDevice::is_guest_ready() const noexcept {
    if (ctrl_ == nullptr) {
        return false;
    }
    return std::atomic_ref<uint32_t>(ctrl_->guest_ready).load(std::memory_order_acquire) != 0u;
}

uint32_t QivBalloonDevice::ballooned_slab_count() const noexcept {
    std::lock_guard lock(state_mutex_);
    return static_cast<uint32_t>(ballooned_slabs_.size());
}

void QivBalloonDevice::worker_loop() noexcept {
    HANDLE wait_handles[2] = {stop_event_, bus_alloc_.doorbell_event};

    while (!stop_flag_.load(std::memory_order_acquire)) {
        bool drained_any = false;
        while (g2h_ring_->readable_bytes() >= sizeof(QivBalloonRsp)) {
            QivBalloonRsp rsp{};
            if (g2h_ring_->pop(std::as_writable_bytes(std::span<QivBalloonRsp>(&rsp, 1u))) != sizeof(rsp)) {
                break;
            }
            drained_any = true;
            {
                std::lock_guard lock(rsp_mutex_);
                completed_rsps_[rsp.req_id] = rsp;
            }
            rsp_cv_.notify_all();
        }
        if (drained_any) {
            continue;
        }

        // Dekker sleep protocol: publish host_sleeping=1 + seq_cst fence before WaitForMultipleObjects.
        g2h_ring_->set_host_sleeping(true);
        if (g2h_ring_->readable_bytes() < sizeof(QivBalloonRsp) &&
            !stop_flag_.load(std::memory_order_acquire)) {
            (void)WaitForMultipleObjects(2u, wait_handles, FALSE, INFINITE);
        }
        g2h_ring_->set_host_sleeping(false);
    }
}

std::expected<QivBalloonRsp, std::string> QivBalloonDevice::send_rpc(
    uint32_t opcode,
    uint32_t slab_index,
    uint64_t slab_gpa,
    uint32_t timeout_ms) {
    if (stop_flag_.load(std::memory_order_acquire)) {
        return std::unexpected("QivBalloonDevice: device stopped");
    }

    // Wait briefly if guest kernel driver is still completing probe during early boot.
    const auto ready_dl = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (!is_guest_ready()) {
        if (stop_flag_.load(std::memory_order_acquire)) {
            return std::unexpected("QivBalloonDevice: stopped while waiting for guest_ready");
        }
        if (std::chrono::steady_clock::now() >= ready_dl) {
            return std::unexpected("QivBalloonDevice: guest qiv_balloon driver not ready");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }

    QivBalloonReq req{};
    req.req_id = next_req_id_.fetch_add(1u, std::memory_order_relaxed);
    req.opcode = opcode;
    req.slab_index = slab_index;
    req.slab_gpa = slab_gpa;
    req.slab_size = QIV_SLAB_SIZE;

    bool unused_ring = false;
    if (!h2g_ring_->push(std::as_bytes(std::span<const QivBalloonReq>(&req, 1u)), unused_ring)) {
        return std::unexpected("QivBalloonDevice: h2g_ring full");
    }
    std::atomic_ref<uint32_t>(ctrl_->host_irq_pending).store(1u, std::memory_order_release);
    bus_->raise_device_irq(bus_alloc_.slot);

    std::unique_lock lock(rsp_mutex_);
    if (completed_rsps_.size() > 64u) {
        // Bound map growth if earlier timed-out requests eventually delivered late replies.
        completed_rsps_.clear();
    }
    const auto dl = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (!stop_flag_.load(std::memory_order_acquire)) {
        if (auto it = completed_rsps_.find(req.req_id); it != completed_rsps_.end()) {
            const QivBalloonRsp rsp = it->second;
            completed_rsps_.erase(it);
            return rsp;
        }
        if (rsp_cv_.wait_until(lock, dl) == std::cv_status::timeout) {
            // Re-check once after timeout in case the reply raced with deadline expiration.
            if (auto it = completed_rsps_.find(req.req_id); it != completed_rsps_.end()) {
                const QivBalloonRsp rsp = it->second;
                completed_rsps_.erase(it);
                return rsp;
            }
            return std::unexpected("QivBalloonDevice: RPC timed out");
        }
    }
    return std::unexpected("QivBalloonDevice: stopped while awaiting RPC response");
}

QivBalloonDevice::DeflateResult QivBalloonDevice::deflate_slab_locked(
    uint32_t slab_index,
    uint32_t timeout_ms) {
    if (slab_index == 0u || slab_index >= slabs_->slab_count() || slab_index >= QIV_BALLOON_MAX_SLABS) {
        return {DeflateOutcome::FatalError,
                "QivBalloonDevice::request_deflate_slab: invalid or protected slab_index"};
    }
    const uint32_t floor_slabs = std::max<uint32_t>(1u, cfg_.min_committed_slabs);
    if (slabs_->committed_slab_count() <= floor_slabs) {
        return {DeflateOutcome::FloorReached,
                "QivBalloonDevice::request_deflate_slab: min_committed_slabs floor reached"};
    }
    if (!slabs_->is_slab_committed(slab_index)) {
        return {DeflateOutcome::SkippedNotCommitted,
                "QivBalloonDevice::request_deflate_slab: slab is not committed"};
    }

    const uint64_t gpa = slabs_->slab_gpa(slab_index);
    auto rsp = send_rpc(QIV_BALLOON_OP_DEFLATE_SLAB, slab_index, gpa, timeout_ms);
    if (!rsp.has_value()) {
        return {DeflateOutcome::FatalError, rsp.error()};
    }
    if (rsp->status != QIV_BALLOON_STATUS_OK) {
        return {DeflateOutcome::SlabBusy,
                "QivBalloonDevice::request_deflate_slab: guest refused (BUSY/unmovable)"};
    }

    // Attempt zero-reference WHvUnmapGpaRange + VirtualFree(MEM_DECOMMIT) (Pitfall #3).
    auto decommit_res = slabs_->decommit_slab(slab_index);
    if (!decommit_res.has_value()) {
        // Review Focus #1: active SlabLease blocked host decommit; immediately roll back in guest
        // so the 64 MiB contig range is returned cleanly to Linux's buddy allocator.
        const auto rollback = send_rpc(QIV_BALLOON_OP_INFLATE_SLAB, slab_index, gpa, timeout_ms);
        if (!rollback.has_value()) {
            return {DeflateOutcome::FatalError,
                    decommit_res.error() + "; guest inflate rollback failed: " + rollback.error()};
        }
        return {DeflateOutcome::SlabBusy, decommit_res.error()};
    }

    {
        std::lock_guard lock(state_mutex_);
        ballooned_slabs_.insert(slab_index);
    }
    return {DeflateOutcome::Reclaimed, {}};
}

std::expected<void, std::string> QivBalloonDevice::request_deflate_slab(
    uint32_t slab_index,
    uint32_t timeout_ms) {
    std::lock_guard rpc_lock(rpc_mutex_);
    const auto res = deflate_slab_locked(slab_index, timeout_ms);
    if (res.outcome != DeflateOutcome::Reclaimed) {
        return std::unexpected(res.error);
    }
    return {};
}

std::expected<uint32_t, std::string> QivBalloonDevice::request_reclaim_slabs(
    uint32_t target_slabs,
    uint32_t timeout_ms) {
    if (target_slabs == 0u) {
        return 0u;
    }
    if (stop_flag_.load(std::memory_order_acquire)) {
        return std::unexpected("QivBalloonDevice: device stopped");
    }

    std::lock_guard rpc_lock(rpc_mutex_);
    uint32_t reclaimed = 0u;
    const size_t total_slabs = std::min<size_t>(slabs_->slab_count(), QIV_BALLOON_MAX_SLABS);
    const uint32_t floor_slabs = std::max<uint32_t>(1u, cfg_.min_committed_slabs);

    for (size_t idx = total_slabs; idx > floor_slabs && reclaimed < target_slabs; --idx) {
        const uint32_t slab_index = static_cast<uint32_t>(idx - 1u);
        const auto res = deflate_slab_locked(slab_index, timeout_ms);
        if (res.outcome == DeflateOutcome::Reclaimed) {
            ++reclaimed;
        } else if (res.outcome == DeflateOutcome::FloorReached) {
            break;
        } else if (res.outcome == DeflateOutcome::FatalError) {
            if (reclaimed > 0u) {
                return reclaimed;
            }
            return std::unexpected(res.error);
        }
    }
    return reclaimed;
}

std::expected<void, std::string> QivBalloonDevice::request_inflate_slab(
    uint32_t slab_index,
    uint32_t timeout_ms) {
    std::lock_guard rpc_lock(rpc_mutex_);
    if (slab_index == 0u || slab_index >= slabs_->slab_count() || slab_index >= QIV_BALLOON_MAX_SLABS) {
        return std::unexpected("QivBalloonDevice::request_inflate_slab: invalid slab_index");
    }

    // Commit + WHvMapGpaRange BEFORE telling guest to free_contig_range() so guest never faults!
    auto commit_res = slabs_->commit_slab(slab_index);
    if (!commit_res.has_value()) {
        return std::unexpected(commit_res.error());
    }

    const uint64_t gpa = slabs_->slab_gpa(slab_index);
    auto rsp = send_rpc(QIV_BALLOON_OP_INFLATE_SLAB, slab_index, gpa, timeout_ms);
    if (!rsp.has_value()) {
        return std::unexpected(rsp.error());
    }
    if (rsp->status != QIV_BALLOON_STATUS_OK) {
        return std::unexpected("QivBalloonDevice::request_inflate_slab: guest returned error");
    }

    {
        std::lock_guard lock(state_mutex_);
        ballooned_slabs_.erase(slab_index);
    }
    return {};
}

std::expected<uint32_t, std::string> QivBalloonDevice::request_inflate_all(uint32_t timeout_ms) {
    std::vector<uint32_t> to_inflate;
    {
        std::lock_guard lock(state_mutex_);
        to_inflate.assign(ballooned_slabs_.begin(), ballooned_slabs_.end());
    }
    std::sort(to_inflate.begin(), to_inflate.end());

    uint32_t inflated = 0u;
    for (uint32_t slab_idx : to_inflate) {
        auto res = request_inflate_slab(slab_idx, timeout_ms);
        if (!res.has_value()) {
            return std::unexpected(res.error());
        }
        ++inflated;
    }
    return inflated;
}

std::expected<QivBalloonStats, std::string> QivBalloonDevice::query_guest_stats(uint32_t timeout_ms) {
    std::lock_guard rpc_lock(rpc_mutex_);
    auto rsp = send_rpc(QIV_BALLOON_OP_QUERY_STATS, 0u, 0ULL, timeout_ms);
    if (!rsp.has_value()) {
        return std::unexpected(rsp.error());
    }
    if (rsp->status != QIV_BALLOON_STATUS_OK) {
        return std::unexpected("QivBalloonDevice::query_guest_stats: guest returned error");
    }
    QivBalloonStats stats{};
    stats.guest_mem_total_kb = rsp->guest_mem_total_kb;
    stats.guest_mem_free_kb = rsp->guest_mem_free_kb;
    stats.guest_mem_avail_kb = rsp->guest_mem_avail_kb;
    stats.guest_zram_used_kb = rsp->guest_zram_used_kb;
    stats.ballooned_slabs = rsp->ballooned_slabs;
    return stats;
}

} // namespace qiv::devices

// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <qiv/abi/qiv_ring.h>
#include <qiv/abi/qiv_video_abi.h>
#include <qiv/video_wire_validation.hpp>
#include "devices/qiv_video_backend.hpp"
#include "vmm/qiv_bus.hpp"
#include "vmm/slab_allocator.hpp"

#include <Windows.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <unordered_map>

namespace qiv::devices {

struct QivVideoMemoryOps {
    std::function<bool(uint64_t, std::span<std::byte>)> read_gpa;
    std::function<bool(uint64_t, std::span<const std::byte>)> write_gpa;
    std::function<std::span<const uint64_t>(uint32_t slot, uint32_t page_count)> sg_slot_view;
};

// Pure host-side video command dispatcher enforcing wire bounds, SG GPA validity,
// per-UID + global session quotas, and kernel-reported (uid, tgid) session ownership.
class QivVideoDispatcher {
public:
    QivVideoDispatcher(IVideoCodecBackend* backend, QivVideoMemoryOps mem_ops);

    [[nodiscard]] QivVideoRsp handle_request(const QivVideoReq& req);
    void destroy_all_sessions();

    [[nodiscard]] uint32_t supported_codecs_mask() const noexcept;
    [[nodiscard]] uint32_t live_sessions() const noexcept;
    [[nodiscard]] uint32_t live_surfaces() const noexcept;
    [[nodiscard]] uint64_t rejected_requests() const noexcept {
        return rejected_requests_.load(std::memory_order_acquire);
    }

private:
    struct OwnedSession {
        uint32_t codec_id = 0u;
        uint32_t owner_uid = 0u;
        uint32_t owner_tgid = 0u;
        uint32_t on_behalf_uid = 0u;
        bool is_encoder = false;
    };

    [[nodiscard]] bool read_sg_payload(
        std::span<const uint64_t> validated_pages,
        uint32_t byte_len,
        std::vector<uint8_t>& out_buf);
    [[nodiscard]] bool write_sg_payload(
        std::span<const uint64_t> validated_pages,
        std::span<const uint8_t> data) noexcept;
    void note_rejection() noexcept {
        rejected_requests_.fetch_add(1ULL, std::memory_order_relaxed);
    }

    IVideoCodecBackend* backend_ = nullptr;
    QivVideoMemoryOps mem_ops_{};
    mutable std::mutex mutex_;
    uint32_t next_session_id_ = 1u;
    qiv::video::VideoSessionQuota quota_{};
    std::unordered_map<uint32_t, OwnedSession> sessions_;
    std::atomic<uint32_t> live_sessions_{0u};
    std::atomic<uint64_t> rejected_requests_{0ULL};
};

// Paravirtualized hardware video device (QIV_DEV_VIDEO = 9) on QivBus.
// Zero-idle-CPU worker blocks on WaitForMultipleObjects({doorbell_event, stop_event}).
class QivVideoDevice {
public:
    ~QivVideoDevice();

    QivVideoDevice(const QivVideoDevice&) = delete;
    QivVideoDevice& operator=(const QivVideoDevice&) = delete;
    QivVideoDevice(QivVideoDevice&&) = delete;
    QivVideoDevice& operator=(QivVideoDevice&&) = delete;

    [[nodiscard]] static std::expected<std::unique_ptr<QivVideoDevice>, std::string> create(
        qiv::vmm::QivBus& bus,
        qiv::vmm::SlabAllocator& slabs,
        IVideoCodecBackend* backend);

    void start();
    void stop();

    [[nodiscard]] uint32_t supported_codecs_mask() const noexcept;
    [[nodiscard]] uint32_t live_sessions() const noexcept;
    [[nodiscard]] uint32_t live_surfaces() const noexcept;
    [[nodiscard]] uint64_t rejected_requests() const noexcept;
    [[nodiscard]] uint64_t dropped_responses() const noexcept {
        return dropped_responses_.load(std::memory_order_acquire);
    }

private:
    QivVideoDevice() = default;
    void worker_loop();

    qiv::vmm::QivBus* bus_ = nullptr;
    qiv::vmm::QivBusAllocation alloc_{};
    QivVideoControlPage* ctrl_ = nullptr;
    std::optional<qiv::abi::SpscRingView> req_ring_;
    std::optional<qiv::abi::SpscRingView> rsp_ring_;
    std::unique_ptr<QivVideoDispatcher> dispatcher_;

    HANDLE stop_event_ = nullptr;
    std::atomic<bool> stop_flag_{false};
    std::atomic<uint64_t> dropped_responses_{0ULL};
    bool started_ = false;
    std::thread worker_;
};

} // namespace qiv::devices

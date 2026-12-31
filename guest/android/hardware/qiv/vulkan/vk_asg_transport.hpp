// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <qiv/abi/qiv_asg_abi.h>
#include <qiv/abi/qiv_ring.h>
#include <qiv/gfx/vk_wire_codec.hpp>

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <span>
#include <vector>

namespace qiv::vk {

// Synchronous packet/reply transport for the guest Vulkan 1.3 ICD over /dev/qiv_asg
// (`flags = kAsgFlagVulkanStream`), supporting chunked streams > ring capacity and
// immediate teardown when the host sets QIV_ASG_CTX_STATE_ERROR / host_error != 0.
class QivVkConnection {
public:
    static constexpr uint32_t kAsgFlagVulkanStream = 1u;

    QivVkConnection() = default;
    ~QivVkConnection();

    QivVkConnection(const QivVkConnection&) = delete;
    QivVkConnection& operator=(const QivVkConnection&) = delete;
    QivVkConnection(QivVkConnection&&) = delete;
    QivVkConnection& operator=(QivVkConnection&&) = delete;

    [[nodiscard]] bool open_and_connect(uint32_t open_flags = kAsgFlagVulkanStream) noexcept;
    void close() noexcept;

    [[nodiscard]] bool is_connected() const noexcept;
    [[nodiscard]] bool host_aborted() const noexcept;
    [[nodiscard]] uint32_t last_host_error() const noexcept;
    [[nodiscard]] uint32_t ctx_id() const noexcept { return ctx_id_; }

    // Allocates a real Linux sync_file fd bound to sync_id (or pre-signaled via flags).
    [[nodiscard]] int create_sync_fence(
        uint64_t sync_id,
        uint32_t flags = 0u,
        int* out_errno = nullptr) const noexcept;

    // Sends a single wire packet and waits for the matching reply header + payload.
    // Acquires io_mutex_ internally so multi-threaded queue/resource calls cannot interleave
    // bytes on the shared SPSC rings. Closes the connection if stream framing fails.
    [[nodiscard]] bool transact(
        std::span<const uint8_t> request_packet,
        QivVkReplyHeader& out_header,
        std::vector<uint8_t>& out_payload);

private:
    [[nodiscard]] bool send_all_unlocked(std::span<const uint8_t> data) noexcept;
    [[nodiscard]] bool recv_all_unlocked(std::span<uint8_t> dst) noexcept;
    void notify_host_unlocked() const noexcept;
    [[nodiscard]] bool wait_host_irq_unlocked(uint32_t timeout_ms) const noexcept;
    void close_unlocked() noexcept;

    mutable std::mutex io_mutex_;
    int fd_ = -1;
    void* mapped_ = nullptr;
    size_t mapped_size_ = 0u;
    uint32_t ctx_id_ = 0u;
    int32_t opened_pid_ = 0;
    QivAsgContextHeader* hdr_ = nullptr;
    std::optional<qiv::abi::SpscRingView> to_host_;
    std::optional<qiv::abi::SpscRingView> from_host_;
};

} // namespace qiv::vk

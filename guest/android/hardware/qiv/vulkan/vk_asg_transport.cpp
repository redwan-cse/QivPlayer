// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "vk_asg_transport.hpp"

#include <errno.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <thread>

namespace qiv::vk {

QivVkConnection::~QivVkConnection() {
    close();
}

bool QivVkConnection::open_and_connect(uint32_t open_flags) noexcept {
    std::lock_guard lock(io_mutex_);
    if (fd_ >= 0 && mapped_ != nullptr && opened_pid_ == static_cast<int32_t>(::getpid()) &&
        !host_aborted()) {
        return true;
    }
    close_unlocked();

    const int fd = ::open("/dev/qiv_asg", O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }

    QivAsgCreateCtxIoctl req{};
    req.flags = open_flags;
    if (::ioctl(fd, QIV_ASG_IOCTL_CREATE_CTX, &req) < 0 || req.slot_size < QIV_ASG_SLOT_SIZE) {
        (void)::close(fd);
        return false;
    }

    void* mem = ::mmap(
        nullptr,
        static_cast<size_t>(req.slot_size),
        PROT_READ | PROT_WRITE,
        MAP_SHARED,
        fd,
        0);
    if (mem == MAP_FAILED) {
        (void)::close(fd);
        return false;
    }

    auto* base = static_cast<uint8_t*>(mem);
    if (req.to_host_offset + QIV_ASG_TO_HOST_REGION_SIZE > req.slot_size ||
        req.from_host_offset + QIV_ASG_FROM_HOST_REGION_SIZE > req.slot_size) {
        (void)::munmap(mem, static_cast<size_t>(req.slot_size));
        (void)::close(fd);
        return false;
    }

    auto to_host = qiv::abi::SpscRingView::attach(
        base + req.to_host_offset,
        sizeof(QivRingHeader) + QIV_ASG_TO_HOST_RING_CAPACITY);
    auto from_host = qiv::abi::SpscRingView::attach(
        base + req.from_host_offset,
        sizeof(QivRingHeader) + QIV_ASG_FROM_HOST_RING_CAPACITY);
    if (!to_host.has_value() || !from_host.has_value()) {
        (void)::munmap(mem, static_cast<size_t>(req.slot_size));
        (void)::close(fd);
        return false;
    }

    auto* hdr = reinterpret_cast<QivAsgContextHeader*>(base + QIV_ASG_CTX_HEADER_OFFSET);
    if (hdr->magic != QIV_ASG_MAGIC || hdr->version != QIV_ASG_VERSION) {
        (void)::munmap(mem, static_cast<size_t>(req.slot_size));
        (void)::close(fd);
        return false;
    }

    fd_ = fd;
    mapped_ = mem;
    mapped_size_ = static_cast<size_t>(req.slot_size);
    ctx_id_ = req.ctx_id;
    opened_pid_ = static_cast<int32_t>(::getpid());
    hdr_ = hdr;
    to_host_ = *to_host;
    from_host_ = *from_host;

    if (host_aborted()) {
        close_unlocked();
        return false;
    }
    return true;
}

void QivVkConnection::close() noexcept {
    std::lock_guard lock(io_mutex_);
    close_unlocked();
}

void QivVkConnection::close_unlocked() noexcept {
    to_host_.reset();
    from_host_.reset();
    hdr_ = nullptr;
    if (mapped_ != nullptr) {
        (void)::munmap(mapped_, mapped_size_);
        mapped_ = nullptr;
        mapped_size_ = 0u;
    }
    if (fd_ >= 0) {
        (void)::close(fd_);
        fd_ = -1;
    }
    ctx_id_ = 0u;
    opened_pid_ = 0;
}

bool QivVkConnection::host_aborted() const noexcept {
    if (hdr_ == nullptr) {
        return true;
    }
    const uint32_t state = std::atomic_ref<uint32_t>(hdr_->state).load(std::memory_order_acquire);
    const uint32_t host_err =
        std::atomic_ref<uint32_t>(hdr_->host_error).load(std::memory_order_acquire);
    return state != QIV_ASG_CTX_STATE_ACTIVE || host_err != 0u;
}

uint32_t QivVkConnection::last_host_error() const noexcept {
    if (hdr_ == nullptr) {
        return 0u;
    }
    return std::atomic_ref<uint32_t>(hdr_->host_error).load(std::memory_order_acquire);
}

bool QivVkConnection::is_connected() const noexcept {
    return fd_ >= 0 && mapped_ != nullptr && opened_pid_ == static_cast<int32_t>(::getpid()) &&
           to_host_.has_value() && from_host_.has_value() && !host_aborted();
}

int QivVkConnection::create_sync_fence(
    uint64_t sync_id,
    uint32_t flags,
    int* out_errno) const noexcept {
    if (out_errno != nullptr) {
        *out_errno = 0;
    }
    std::lock_guard lock(io_mutex_);
    if (fd_ < 0 || opened_pid_ != static_cast<int32_t>(::getpid()) || host_aborted()) {
        if (out_errno != nullptr) {
            *out_errno = EBADF;
        }
        return -1;
    }
    QivAsgSyncFenceIoctl req{};
    req.sync_id = sync_id;
    req.out_fd = -1;
    req.flags = flags;
    if (::ioctl(fd_, QIV_ASG_IOCTL_CREATE_SYNC_FENCE, &req) < 0) {
        if (out_errno != nullptr) {
            *out_errno = errno;
        }
        return -1;
    }
    return req.out_fd;
}

void QivVkConnection::notify_host_unlocked() const noexcept {
    if (fd_ >= 0) {
        (void)::ioctl(fd_, QIV_ASG_IOCTL_NOTIFY);
    }
}

bool QivVkConnection::wait_host_irq_unlocked(uint32_t timeout_ms) const noexcept {
    if (fd_ < 0) {
        return false;
    }
    uint32_t ms = (timeout_ms == 0u) ? 1u : timeout_ms;
    if (::ioctl(fd_, QIV_ASG_IOCTL_WAIT, &ms) == 0) {
        return true;
    }
    return errno == EINTR || errno == ETIMEDOUT;
}

bool QivVkConnection::send_all_unlocked(std::span<const uint8_t> data) noexcept {
    size_t sent = 0u;
    uint32_t spins = 0u;
    while (sent < data.size()) {
        if (host_aborted()) {
            return false;
        }
        const uint32_t writable = to_host_->writable_bytes();
        if (writable == 0u) {
            if (spins == 0u || (spins & 15u) == 0u) {
                notify_host_unlocked();
            }
            if (++spins < 64u) {
                std::this_thread::yield();
            } else {
                std::this_thread::sleep_for(std::chrono::microseconds(250));
            }
            continue;
        }
        const size_t chunk = std::min<size_t>(data.size() - sent, writable);
        bool should_ring = false;
        if (to_host_->push(std::as_bytes(data.subspan(sent, chunk)), should_ring)) {
            sent += chunk;
            spins = 0u;
            if (should_ring || (sent < data.size() && chunk == writable)) {
                notify_host_unlocked();
            }
        }
    }
    return true;
}

bool QivVkConnection::recv_all_unlocked(std::span<uint8_t> dst) noexcept {
    size_t got = 0u;
    size_t since_notify = 0u;
    uint32_t spins = 0u;
    while (got < dst.size()) {
        if (host_aborted()) {
            return false;
        }
        const size_t n = from_host_->pop(std::as_writable_bytes(dst.subspan(got)));
        if (n > 0u) {
            got += n;
            since_notify += n;
            spins = 0u;
            // Wake host promptly if draining a large multi-MiB reply so stream_reply doesn't wait 1 ms/MiB.
            if (got < dst.size() && since_notify >= 256u * 1024u) {
                since_notify = 0u;
                notify_host_unlocked();
            }
            continue;
        }
        if ((spins == 0u || (spins & 63u) == 0u) && to_host_->host_sleeping()) {
            notify_host_unlocked();
        }
        if (++spins < 64u) {
            std::this_thread::yield();
        } else {
            if (!wait_host_irq_unlocked(5u)) {
                return false;
            }
        }
    }
    return true;
}

bool QivVkConnection::transact(
    std::span<const uint8_t> request_packet,
    QivVkReplyHeader& out_header,
    std::vector<uint8_t>& out_payload) {
    out_header = {};
    out_payload.clear();
    if (request_packet.empty()) {
        return false;
    }

    std::lock_guard lock(io_mutex_);
    if (!is_connected()) {
        return false;
    }
    if (!send_all_unlocked(request_packet)) {
        close_unlocked();
        return false;
    }

    uint8_t hdr_bytes[sizeof(QivVkReplyHeader)]{};
    if (!recv_all_unlocked(std::span<uint8_t>(hdr_bytes))) {
        close_unlocked();
        return false;
    }
    if (!qiv::gfx::validate_vk_reply_header(hdr_bytes, sizeof(hdr_bytes), out_header)) {
        close_unlocked();
        return false;
    }
    if (out_header.payload_bytes > 0u) {
        out_payload.resize(out_header.payload_bytes);
        if (!recv_all_unlocked(out_payload)) {
            out_payload.clear();
            close_unlocked();
            return false;
        }
    }
    return true;
}

} // namespace qiv::vk

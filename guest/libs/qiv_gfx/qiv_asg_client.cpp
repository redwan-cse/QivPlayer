// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "qiv_asg_client.hpp"

#include <errno.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <thread>

namespace qiv::guest_gfx {

QivAsgConnection::~QivAsgConnection() {
    close_connection();
}

bool QivAsgConnection::host_aborted() const noexcept {
    if (hdr_ == nullptr) {
        return true;
    }
    const uint32_t state = std::atomic_ref<uint32_t>(hdr_->state).load(std::memory_order_acquire);
    const uint32_t err = std::atomic_ref<uint32_t>(hdr_->host_error).load(std::memory_order_acquire);
    return state != QIV_ASG_CTX_STATE_ACTIVE || err != 0u ||
           (stream_ != nullptr && stream_->broken());
}

bool QivAsgConnection::connected() const noexcept {
    return fd_ >= 0 && mapped_ != nullptr && opened_pid_ == static_cast<int32_t>(::getpid()) &&
           !host_aborted();
}

int QivAsgConnection::create_sync_fence(uint64_t sync_id, uint32_t flags) const noexcept {
    if (fd_ < 0 || opened_pid_ != static_cast<int32_t>(::getpid()) || host_aborted()) {
        return -1;
    }
    QivAsgSyncFenceIoctl req{};
    req.sync_id = sync_id;
    req.out_fd = -1;
    req.flags = flags;
    if (::ioctl(fd_, QIV_ASG_IOCTL_CREATE_SYNC_FENCE, &req) < 0) {
        return -1;
    }
    return req.out_fd;
}

bool QivAsgConnection::open_and_connect() {
    if (connected()) {
        return true;
    }
    if (fd_ >= 0 || mapped_ != nullptr) {
        close_connection();
    }

    fd_ = ::open("/dev/qiv_asg", O_RDWR | O_CLOEXEC);
    if (fd_ < 0) {
        std::perror("qiv_asg_client: open(/dev/qiv_asg)");
        return false;
    }

    QivAsgCreateCtxIoctl req{};
    int create_rc = -1;
    // Retry briefly on EAGAIN while host GpuWorkerSupervisor finishes respawning qiv_gpu_worker.exe.
    for (int attempt = 0; attempt < 60; ++attempt) {
        req = QivAsgCreateCtxIoctl{};
        req.flags = 0u;
        create_rc = ::ioctl(fd_, QIV_ASG_IOCTL_CREATE_CTX, &req);
        if (create_rc == 0 || (errno != EAGAIN && errno != EINTR)) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    if (create_rc < 0) {
        std::perror("qiv_asg_client: ioctl(QIV_ASG_IOCTL_CREATE_CTX)");
        ::close(fd_);
        fd_ = -1;
        return false;
    }

    void* mem = ::mmap(
        nullptr,
        static_cast<size_t>(req.slot_size),
        PROT_READ | PROT_WRITE,
        MAP_SHARED,
        fd_,
        0);
    if (mem == MAP_FAILED) {
        std::perror("qiv_asg_client: mmap(/dev/qiv_asg)");
        ::close(fd_);
        fd_ = -1;
        return false;
    }

    mapped_ = mem;
    mapped_size_ = static_cast<size_t>(req.slot_size);
    ctx_id_ = req.ctx_id;
    opened_pid_ = static_cast<int32_t>(::getpid());

    auto* base = static_cast<uint8_t*>(mapped_);
    auto* hdr = reinterpret_cast<QivAsgContextHeader*>(base + QIV_ASG_CTX_HEADER_OFFSET);
    if (hdr->magic != QIV_ASG_MAGIC || hdr->version != QIV_ASG_VERSION) {
        std::fprintf(stderr, "qiv_asg_client: invalid ASG context header\n");
        close_connection();
        return false;
    }
    hdr_ = hdr;

    auto to_host = qiv::abi::SpscRingView::attach(
        base + req.to_host_offset,
        sizeof(QivRingHeader) + QIV_ASG_TO_HOST_RING_CAPACITY);
    auto from_host = qiv::abi::SpscRingView::attach(
        base + req.from_host_offset,
        sizeof(QivRingHeader) + QIV_ASG_FROM_HOST_RING_CAPACITY);
    if (!to_host.has_value() || !from_host.has_value()) {
        std::fprintf(stderr, "qiv_asg_client: failed to attach SPSC rings\n");
        close_connection();
        return false;
    }

    const int raw_fd = fd_;
    QivAsgContextHeader* const raw_hdr = hdr_;
    stream_ = std::make_unique<qiv::gfx::QivGuestRingIOStream>(
        *to_host,
        *from_host,
        [raw_fd]() { (void)::ioctl(raw_fd, QIV_ASG_IOCTL_NOTIFY); },
        [raw_fd](uint32_t timeout_ms) { (void)::ioctl(raw_fd, QIV_ASG_IOCTL_WAIT, &timeout_ms); },
        65536u,
        [raw_hdr]() noexcept -> bool {
            const uint32_t state = std::atomic_ref<uint32_t>(raw_hdr->state).load(std::memory_order_acquire);
            const uint32_t err = std::atomic_ref<uint32_t>(raw_hdr->host_error).load(std::memory_order_acquire);
            return state != QIV_ASG_CTX_STATE_ACTIVE || err != 0u;
        });

    rc_enc_ = std::make_unique<renderControl_qiv_encoder_context_t>(stream_.get(), &checksum_);
    egl_enc_ = std::make_unique<egl_qiv_encoder_context_t>(stream_.get(), &checksum_);
    gl2_enc_ = std::make_unique<gles2_qiv_encoder_context_t>(stream_.get(), &checksum_);
    if (host_aborted()) {
        close_connection();
        return false;
    }
    return true;
}

void QivAsgConnection::close_connection() noexcept {
    if (stream_ && !host_aborted()) {
        stream_->flush();
    }
    gl2_enc_.reset();
    egl_enc_.reset();
    rc_enc_.reset();
    stream_.reset();
    hdr_ = nullptr;

    if (mapped_ != nullptr) {
        (void)::munmap(mapped_, mapped_size_);
        mapped_ = nullptr;
        mapped_size_ = 0;
    }
    if (fd_ >= 0) {
        (void)::close(fd_);
        fd_ = -1;
    }
    opened_pid_ = 0;
}

QivAsgProcessLock acquire_process_asg_connection() {
    static std::mutex s_proc_mu;
    static QivAsgConnection s_proc_conn;
    std::unique_lock<std::mutex> lock(s_proc_mu);
    if (!s_proc_conn.connected()) {
        if (!s_proc_conn.open_and_connect()) {
            return QivAsgProcessLock(std::move(lock), nullptr);
        }
    }
    return QivAsgProcessLock(std::move(lock), &s_proc_conn);
}

} // namespace qiv::guest_gfx

namespace {
thread_local qiv::guest_gfx::QivAsgConnection g_tls_conn;
}

extern "C" {

qiv::guest_gfx::QivAsgConnection* qiv_asg_thread_connection(void) {
    if (!g_tls_conn.connected()) {
        if (!g_tls_conn.open_and_connect()) {
            return nullptr;
        }
    }
    return &g_tls_conn;
}

gles2_qiv_encoder_context_t* qiv_asg_get_gl2_encoder(void) {
    auto* conn = qiv_asg_thread_connection();
    return conn ? &conn->gl2() : nullptr;
}

} // extern "C"

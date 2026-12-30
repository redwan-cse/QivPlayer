// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <qiv/abi/qiv_asg_abi.h>
#include <qiv/gfx/ring_io_stream.hpp>

#include "egl_qiv_enc.h"
#include "gles2_qiv_enc.h"
#include "renderControl_qiv_enc.h"

#include <cstdint>
#include <memory>
#include <mutex>

namespace qiv::guest_gfx {

class QivAsgConnection {
public:
    QivAsgConnection() = default;
    ~QivAsgConnection();

    QivAsgConnection(const QivAsgConnection&) = delete;
    QivAsgConnection& operator=(const QivAsgConnection&) = delete;

    [[nodiscard]] bool open_and_connect();
    void close_connection() noexcept;
    [[nodiscard]] bool connected() const noexcept;
    [[nodiscard]] bool host_aborted() const noexcept;

    [[nodiscard]] renderControl_qiv_encoder_context_t& rc() noexcept { return *rc_enc_; }
    [[nodiscard]] egl_qiv_encoder_context_t& egl() noexcept { return *egl_enc_; }
    [[nodiscard]] gles2_qiv_encoder_context_t& gl2() noexcept { return *gl2_enc_; }
    [[nodiscard]] int create_sync_fence(uint64_t sync_id, uint32_t flags) const noexcept;
    void flush_stream() noexcept {
        if (stream_ && !host_aborted()) {
            stream_->flush();
        }
    }

private:
    int fd_ = -1;
    int32_t opened_pid_ = 0;
    void* mapped_ = nullptr;
    size_t mapped_size_ = 0;
    uint32_t ctx_id_ = 0;
    QivAsgContextHeader* hdr_ = nullptr;

    gfxstream::guest::ChecksumCalculator checksum_{};
    std::unique_ptr<qiv::gfx::QivGuestRingIOStream> stream_;
    std::unique_ptr<renderControl_qiv_encoder_context_t> rc_enc_;
    std::unique_ptr<egl_qiv_encoder_context_t> egl_enc_;
    std::unique_ptr<gles2_qiv_encoder_context_t> gl2_enc_;
};

// RAII lock over a single process-lifetime /dev/qiv_asg slot for non-rendering HAL daemons
// (Gralloc IAllocator/IMapper, HWC3) so multi-threaded Binder pools share one slot & keep
// the host ProcessResourceGroup anchored for the entire process lifetime.
class QivAsgProcessLock {
public:
    QivAsgProcessLock(std::unique_lock<std::mutex> lock, QivAsgConnection* conn) noexcept
        : lock_(std::move(lock)), conn_(conn) {}

    QivAsgProcessLock(QivAsgProcessLock&&) noexcept = default;
    QivAsgProcessLock& operator=(QivAsgProcessLock&&) noexcept = default;
    QivAsgProcessLock(const QivAsgProcessLock&) = delete;
    QivAsgProcessLock& operator=(const QivAsgProcessLock&) = delete;

    [[nodiscard]] QivAsgConnection* get() const noexcept { return conn_; }
    [[nodiscard]] explicit operator bool() const noexcept { return conn_ != nullptr; }
    [[nodiscard]] QivAsgConnection* operator->() const noexcept { return conn_; }

private:
    std::unique_lock<std::mutex> lock_;
    QivAsgConnection* conn_ = nullptr;
};

[[nodiscard]] QivAsgProcessLock acquire_process_asg_connection();

} // namespace qiv::guest_gfx

extern "C" {
__attribute__((visibility("default"))) qiv::guest_gfx::QivAsgConnection* qiv_asg_thread_connection(void);
__attribute__((visibility("default"))) gles2_qiv_encoder_context_t* qiv_asg_get_gl2_encoder(void);
}

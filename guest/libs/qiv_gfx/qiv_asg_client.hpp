// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <qiv/abi/qiv_asg_abi.h>
#include <qiv/gfx/ring_io_stream.hpp>

#include "egl_qiv_enc.h"
#include "gles2_qiv_enc.h"
#include "renderControl_qiv_enc.h"

#include <cstdint>
#include <memory>

namespace qiv::guest_gfx {

class QivAsgConnection {
public:
    QivAsgConnection() = default;
    ~QivAsgConnection();

    QivAsgConnection(const QivAsgConnection&) = delete;
    QivAsgConnection& operator=(const QivAsgConnection&) = delete;

    [[nodiscard]] bool open_and_connect();
    void close_connection() noexcept;
    [[nodiscard]] bool connected() const noexcept { return fd_ >= 0 && mapped_ != nullptr; }

    [[nodiscard]] renderControl_qiv_encoder_context_t& rc() noexcept { return *rc_enc_; }
    [[nodiscard]] egl_qiv_encoder_context_t& egl() noexcept { return *egl_enc_; }
    [[nodiscard]] gles2_qiv_encoder_context_t& gl2() noexcept { return *gl2_enc_; }
    void flush_stream() noexcept {
        if (stream_) {
            stream_->flush();
        }
    }

private:
    int fd_ = -1;
    void* mapped_ = nullptr;
    size_t mapped_size_ = 0;
    uint32_t ctx_id_ = 0;

    gfxstream::guest::ChecksumCalculator checksum_{};
    std::unique_ptr<qiv::gfx::QivGuestRingIOStream> stream_;
    std::unique_ptr<renderControl_qiv_encoder_context_t> rc_enc_;
    std::unique_ptr<egl_qiv_encoder_context_t> egl_enc_;
    std::unique_ptr<gles2_qiv_encoder_context_t> gl2_enc_;
};

} // namespace qiv::guest_gfx

extern "C" {
__attribute__((visibility("default"))) qiv::guest_gfx::QivAsgConnection* qiv_asg_thread_connection(void);
__attribute__((visibility("default"))) gles2_qiv_encoder_context_t* qiv_asg_get_gl2_encoder(void);
}

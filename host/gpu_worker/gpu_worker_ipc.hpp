// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <qiv/gfx/gpu_worker_ipc_wire.hpp>

#include <Windows.h>

#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <string>
#include <vector>

namespace qiv::gpu_worker {

// RAII overlapped Win32 named pipe supporting cancellable reads/writes (zero hang on peer crash).
class GpuIpcPipe {
public:
    GpuIpcPipe() = default;
    GpuIpcPipe(HANDLE pipe, std::wstring name) noexcept;
    ~GpuIpcPipe();

    GpuIpcPipe(GpuIpcPipe&& other) noexcept;
    GpuIpcPipe& operator=(GpuIpcPipe&& other) noexcept;
    GpuIpcPipe(const GpuIpcPipe&) = delete;
    GpuIpcPipe& operator=(const GpuIpcPipe&) = delete;

    [[nodiscard]] bool valid() const noexcept {
        return pipe_ != INVALID_HANDLE_VALUE && pipe_ != nullptr;
    }
    [[nodiscard]] HANDLE native_handle() const noexcept { return pipe_; }
    [[nodiscard]] const std::wstring& pipe_name() const noexcept { return pipe_name_; }

    [[nodiscard]] bool accept_client(HANDLE stop_event, uint32_t timeout_ms) noexcept;

    [[nodiscard]] bool write_message(
        GpuIpcOpcode opcode,
        uint64_t req_id,
        std::span<const std::byte> body,
        HANDLE stop_event,
        uint32_t timeout_ms) noexcept;

    [[nodiscard]] bool read_message(
        GpuIpcHeader& out_hdr,
        std::vector<uint8_t>& out_body,
        HANDLE stop_event,
        uint32_t timeout_ms) noexcept;

    void close() noexcept;

private:
    [[nodiscard]] bool write_exact(
        const void* data,
        size_t len,
        HANDLE stop_event,
        uint32_t timeout_ms) noexcept;

    [[nodiscard]] bool read_exact(
        void* data,
        size_t len,
        HANDLE stop_event,
        uint32_t timeout_ms) noexcept;

    HANDLE pipe_ = INVALID_HANDLE_VALUE;
    std::wstring pipe_name_;
};

// Creates an ACL-hardened private duplex named pipe (`\\.\pipe\qiv_gpu_<pid>_<nonce>`):
// PIPE_REJECT_REMOTE_CLIENTS | FILE_FLAG_FIRST_PIPE_INSTANCE | FILE_FLAG_OVERLAPPED,
// DACL restricted strictly to the current user SID (+ optional worker SID) and Low-IL label
// so sandboxed Low-IL qiv_gpu_worker.exe can connect while no remote or other-user client can.
[[nodiscard]] std::expected<GpuIpcPipe, std::string> create_private_gpu_pipe(
    uint32_t host_pid,
    uint64_t nonce,
    PSID worker_extra_sid = nullptr);

// Connects from qiv_gpu_worker.exe with SECURITY_ANONYMOUS + FILE_FLAG_OVERLAPPED.
[[nodiscard]] std::expected<GpuIpcPipe, std::string> connect_private_gpu_pipe(
    const std::wstring& pipe_name,
    HANDLE stop_event,
    uint32_t timeout_ms);

} // namespace qiv::gpu_worker

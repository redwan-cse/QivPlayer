// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "gpu_worker/gpu_worker_ipc.hpp"

#include <AclAPI.h>
#include <sddl.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <utility>

namespace qiv::gpu_worker {

namespace {

constexpr DWORD kPipeBufferBytes = 256u * 1024u;

std::string format_win32_err(const char* step, DWORD err) {
    char buf[192]{};
    std::snprintf(buf, sizeof(buf), "%s failed (Win32 error %lu)", step, static_cast<unsigned long>(err));
    return std::string(buf);
}

struct LocalFreeDeleter {
    void operator()(void* p) const noexcept {
        if (p != nullptr) {
            LocalFree(p);
        }
    }
};

struct UniqueHandle {
    HANDLE h = nullptr;
    ~UniqueHandle() {
        if (h != nullptr && h != INVALID_HANDLE_VALUE) {
            CloseHandle(h);
        }
    }
    UniqueHandle() = default;
    explicit UniqueHandle(HANDLE handle) noexcept : h(handle) {}
    UniqueHandle(const UniqueHandle&) = delete;
    UniqueHandle& operator=(const UniqueHandle&) = delete;
};

[[nodiscard]] bool wait_overlapped_or_cancel(
    HANDLE pipe,
    OVERLAPPED& ov,
    HANDLE stop_event,
    uint32_t timeout_ms,
    DWORD& out_bytes) noexcept {
    HANDLE handles[2] = {ov.hEvent, stop_event};
    const DWORD count = (stop_event != nullptr) ? 2u : 1u;
    const DWORD wait_rc = WaitForMultipleObjects(count, handles, FALSE, timeout_ms);
    if (wait_rc == WAIT_OBJECT_0) {
        return GetOverlappedResult(pipe, &ov, &out_bytes, FALSE) != FALSE;
    }
    // Always cancel pending overlapped I/O and wait for kernel completion before
    // returning so the caller's stack-allocated OVERLAPPED is never freed in flight.
    (void)CancelIoEx(pipe, &ov);
    DWORD ignored = 0u;
    (void)GetOverlappedResult(pipe, &ov, &ignored, TRUE);
    out_bytes = 0u;
    return false;
}

} // namespace

GpuIpcPipe::GpuIpcPipe(HANDLE pipe, std::wstring name) noexcept
    : pipe_(pipe), pipe_name_(std::move(name)) {}

GpuIpcPipe::~GpuIpcPipe() {
    close();
}

GpuIpcPipe::GpuIpcPipe(GpuIpcPipe&& other) noexcept
    : pipe_(std::exchange(other.pipe_, INVALID_HANDLE_VALUE)),
      pipe_name_(std::move(other.pipe_name_)) {}

GpuIpcPipe& GpuIpcPipe::operator=(GpuIpcPipe&& other) noexcept {
    if (this != &other) {
        close();
        pipe_ = std::exchange(other.pipe_, INVALID_HANDLE_VALUE);
        pipe_name_ = std::move(other.pipe_name_);
    }
    return *this;
}

void GpuIpcPipe::close() noexcept {
    if (pipe_ != INVALID_HANDLE_VALUE && pipe_ != nullptr) {
        (void)CancelIoEx(pipe_, nullptr);
        CloseHandle(pipe_);
        pipe_ = INVALID_HANDLE_VALUE;
    }
}

bool GpuIpcPipe::accept_client(HANDLE stop_event, uint32_t timeout_ms) noexcept {
    if (!valid()) {
        return false;
    }
    UniqueHandle io_evt(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (io_evt.h == nullptr) {
        return false;
    }
    OVERLAPPED ov{};
    ov.hEvent = io_evt.h;
    if (ConnectNamedPipe(pipe_, &ov) != FALSE) {
        return true;
    }
    const DWORD err = GetLastError();
    if (err == ERROR_PIPE_CONNECTED) {
        return true;
    }
    if (err != ERROR_IO_PENDING) {
        return false;
    }
    DWORD ignored = 0u;
    return wait_overlapped_or_cancel(pipe_, ov, stop_event, timeout_ms, ignored);
}

bool GpuIpcPipe::write_exact(
    const void* data,
    size_t len,
    HANDLE stop_event,
    uint32_t timeout_ms) noexcept {
    if (!valid()) {
        return false;
    }
    const auto* src = static_cast<const uint8_t*>(data);
    UniqueHandle io_evt(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (io_evt.h == nullptr) {
        return false;
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    size_t offset = 0u;
    while (offset < len) {
        if (stop_event != nullptr && WaitForSingleObject(stop_event, 0u) == WAIT_OBJECT_0) {
            return false;
        }
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            return false;
        }
        const uint32_t rem_ms = static_cast<uint32_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(len - offset, 1u * 1024u * 1024u));
        ResetEvent(io_evt.h);
        OVERLAPPED ov{};
        ov.hEvent = io_evt.h;
        DWORD written = 0u;
        if (WriteFile(pipe_, src + offset, chunk, &written, &ov) == FALSE) {
            const DWORD err = GetLastError();
            if (err != ERROR_IO_PENDING) {
                return false;
            }
            if (!wait_overlapped_or_cancel(pipe_, ov, stop_event, std::max<uint32_t>(1u, rem_ms), written)) {
                return false;
            }
        }
        if (written == 0u) {
            return false;
        }
        offset += written;
    }
    return true;
}

bool GpuIpcPipe::read_exact(
    void* data,
    size_t len,
    HANDLE stop_event,
    uint32_t timeout_ms) noexcept {
    if (!valid()) {
        return false;
    }
    auto* dst = static_cast<uint8_t*>(data);
    UniqueHandle io_evt(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (io_evt.h == nullptr) {
        return false;
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    size_t offset = 0u;
    while (offset < len) {
        if (stop_event != nullptr && WaitForSingleObject(stop_event, 0u) == WAIT_OBJECT_0) {
            return false;
        }
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            return false;
        }
        const uint32_t rem_ms = static_cast<uint32_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(len - offset, 1u * 1024u * 1024u));
        ResetEvent(io_evt.h);
        OVERLAPPED ov{};
        ov.hEvent = io_evt.h;
        DWORD got = 0u;
        if (ReadFile(pipe_, dst + offset, chunk, &got, &ov) == FALSE) {
            const DWORD err = GetLastError();
            if (err != ERROR_IO_PENDING) {
                return false;
            }
            if (!wait_overlapped_or_cancel(pipe_, ov, stop_event, std::max<uint32_t>(1u, rem_ms), got)) {
                return false;
            }
        }
        if (got == 0u) {
            return false;
        }
        offset += got;
    }
    return true;
}

bool GpuIpcPipe::write_message(
    GpuIpcOpcode opcode,
    uint64_t req_id,
    std::span<const std::byte> body,
    HANDLE stop_event,
    uint32_t timeout_ms) noexcept {
    if (!valid() || body.size() > max_payload_bytes_for_opcode(static_cast<uint32_t>(opcode))) {
        return false;
    }
    GpuIpcHeader hdr{};
    hdr.magic = kGpuIpcMagic;
    hdr.version = kGpuIpcVersion;
    hdr.opcode = static_cast<uint32_t>(opcode);
    hdr.payload_bytes = static_cast<uint32_t>(body.size());
    hdr.req_id = req_id;
    if (!write_exact(&hdr, sizeof(hdr), stop_event, timeout_ms)) {
        return false;
    }
    if (!body.empty() && !write_exact(body.data(), body.size(), stop_event, timeout_ms)) {
        return false;
    }
    return true;
}

bool GpuIpcPipe::read_message(
    GpuIpcHeader& out_hdr,
    std::vector<uint8_t>& out_body,
    HANDLE stop_event,
    uint32_t timeout_ms) noexcept {
    out_body.clear();
    if (!read_exact(&out_hdr, sizeof(out_hdr), stop_event, timeout_ms)) {
        return false;
    }
    if (!validate_gpu_ipc_header(out_hdr)) {
        return false;
    }
    if (out_hdr.payload_bytes == 0u) {
        return true;
    }
    try {
        out_body.resize(out_hdr.payload_bytes);
    } catch (...) {
        return false;
    }
    if (!read_exact(out_body.data(), out_body.size(), stop_event, timeout_ms)) {
        out_body.clear();
        return false;
    }
    return true;
}

std::expected<GpuIpcPipe, std::string> create_private_gpu_pipe(
    uint32_t host_pid,
    uint64_t nonce,
    PSID worker_extra_sid) {
    wchar_t name_buf[128]{};
    std::swprintf(
        name_buf,
        sizeof(name_buf) / sizeof(name_buf[0]),
        L"\\\\.\\pipe\\qiv_gpu_%lu_%016llx",
        static_cast<unsigned long>(host_pid),
        static_cast<unsigned long long>(nonce));

    // Build an explicit DACL granting pipe access strictly to the current user SID
    // (+ optional worker SID), plus a Low-IL mandatory label SACL so sandboxed Low-IL
    // qiv_gpu_worker.exe can connect while other users & remote clients are denied.
    UniqueHandle token;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token.h) == FALSE) {
        return std::unexpected(format_win32_err("OpenProcessToken", GetLastError()));
    }
    DWORD user_len = 0u;
    (void)GetTokenInformation(token.h, TokenUser, nullptr, 0u, &user_len);
    if (user_len == 0u) {
        return std::unexpected(format_win32_err("GetTokenInformation(TokenUser len)", GetLastError()));
    }
    std::vector<uint8_t> user_buf(user_len);
    if (GetTokenInformation(token.h, TokenUser, user_buf.data(), user_len, &user_len) == FALSE) {
        return std::unexpected(format_win32_err("GetTokenInformation(TokenUser)", GetLastError()));
    }
    auto* const token_user = reinterpret_cast<TOKEN_USER*>(user_buf.data());

    EXPLICIT_ACCESSW ea[2]{};
    ULONG ea_count = 1u;
    ea[0].grfAccessPermissions = FILE_GENERIC_READ | FILE_GENERIC_WRITE;
    ea[0].grfAccessMode = SET_ACCESS;
    ea[0].grfInheritance = NO_INHERITANCE;
    ea[0].Trustee.TrusteeForm = TRUSTEE_IS_SID;
    ea[0].Trustee.TrusteeType = TRUSTEE_IS_USER;
    ea[0].Trustee.ptstrName = static_cast<LPWCH>(token_user->User.Sid);

    if (worker_extra_sid != nullptr) {
        ea[1].grfAccessPermissions = FILE_GENERIC_READ | FILE_GENERIC_WRITE;
        ea[1].grfAccessMode = SET_ACCESS;
        ea[1].grfInheritance = NO_INHERITANCE;
        ea[1].Trustee.TrusteeForm = TRUSTEE_IS_SID;
        ea[1].Trustee.TrusteeType = TRUSTEE_IS_UNKNOWN;
        ea[1].Trustee.ptstrName = static_cast<LPWCH>(worker_extra_sid);
        ea_count = 2u;
    }

    PACL raw_dacl = nullptr;
    const DWORD acl_err = SetEntriesInAclW(ea_count, ea, nullptr, &raw_dacl);
    if (acl_err != ERROR_SUCCESS || raw_dacl == nullptr) {
        return std::unexpected(format_win32_err("SetEntriesInAclW(gpu pipe)", acl_err));
    }
    std::unique_ptr<void, LocalFreeDeleter> dacl_guard(raw_dacl);

    // Low Integrity Mandatory Label SACL ("S:(ML;;NW;;;LW)") permits Low-IL worker connect.
    PSECURITY_DESCRIPTOR raw_label_sd = nullptr;
    if (ConvertStringSecurityDescriptorToSecurityDescriptorW(
            L"S:(ML;;NW;;;LW)", SDDL_REVISION_1, &raw_label_sd, nullptr) == FALSE) {
        return std::unexpected(format_win32_err("ConvertStringSecurityDescriptor(LowIL)", GetLastError()));
    }
    std::unique_ptr<void, LocalFreeDeleter> label_sd_guard(raw_label_sd);

    PACL sacl = nullptr;
    BOOL sacl_present = FALSE;
    BOOL sacl_defaulted = FALSE;
    if (GetSecurityDescriptorSacl(raw_label_sd, &sacl_present, &sacl, &sacl_defaulted) == FALSE) {
        return std::unexpected(format_win32_err("GetSecurityDescriptorSacl", GetLastError()));
    }

    SECURITY_DESCRIPTOR sd{};
    if (InitializeSecurityDescriptor(&sd, SECURITY_DESCRIPTOR_REVISION) == FALSE ||
        SetSecurityDescriptorDacl(&sd, TRUE, raw_dacl, FALSE) == FALSE ||
        (sacl_present && SetSecurityDescriptorSacl(&sd, TRUE, sacl, FALSE) == FALSE)) {
        return std::unexpected(format_win32_err("InitializeSecurityDescriptor(gpu pipe)", GetLastError()));
    }

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.lpSecurityDescriptor = &sd;
    sa.bInheritHandle = FALSE;

    HANDLE pipe = CreateNamedPipeW(
        name_buf,
        PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
        1u,
        kPipeBufferBytes,
        kPipeBufferBytes,
        0u,
        &sa);
    if (pipe == INVALID_HANDLE_VALUE) {
        return std::unexpected(format_win32_err("CreateNamedPipeW(gpu pipe)", GetLastError()));
    }

    return GpuIpcPipe(pipe, std::wstring(name_buf));
}

std::expected<GpuIpcPipe, std::string> connect_private_gpu_pipe(
    const std::wstring& pipe_name,
    HANDLE stop_event,
    uint32_t timeout_ms) {
    if (pipe_name.empty()) {
        return std::unexpected("connect_private_gpu_pipe: empty pipe_name");
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    for (;;) {
        if (stop_event != nullptr && WaitForSingleObject(stop_event, 0u) == WAIT_OBJECT_0) {
            return std::unexpected("connect_private_gpu_pipe: cancelled");
        }
        HANDLE h = CreateFileW(
            pipe_name.c_str(),
            GENERIC_READ | GENERIC_WRITE,
            0u,
            nullptr,
            OPEN_EXISTING,
            FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_ANONYMOUS,
            nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            return GpuIpcPipe(h, pipe_name);
        }
        const DWORD err = GetLastError();
        if (err != ERROR_PIPE_BUSY && err != ERROR_FILE_NOT_FOUND) {
            return std::unexpected(format_win32_err("CreateFileW(gpu pipe)", err));
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            return std::unexpected("connect_private_gpu_pipe: timed out");
        }
        Sleep(2u);
    }
}

} // namespace qiv::gpu_worker

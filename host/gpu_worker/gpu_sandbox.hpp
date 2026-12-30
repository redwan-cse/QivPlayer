// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <Windows.h>

#include <cstdint>
#include <expected>
#include <filesystem>
#include <string>

namespace qiv::gpu_worker {

struct SandboxLaunchOptions {
    std::filesystem::path worker_exe_path;
    std::wstring pipe_name;
    uint64_t job_memory_limit_bytes = 4ULL * 1024ULL * 1024ULL * 1024ULL; // 4 GiB commit ceiling
    bool enable_sandbox = true;
};

// Move-only RAII owner for a launched qiv_gpu_worker.exe child process and its Windows Job Object.
// Because the Job carries JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE, closing job_handle guarantees the
// child cannot survive parent teardown or crash.
class SandboxedWorkerProcess {
public:
    SandboxedWorkerProcess() noexcept = default;
    SandboxedWorkerProcess(
        HANDLE process_handle,
        HANDLE job_handle,
        DWORD pid,
        uint32_t integrity_rid) noexcept;
    ~SandboxedWorkerProcess();

    SandboxedWorkerProcess(const SandboxedWorkerProcess&) = delete;
    SandboxedWorkerProcess& operator=(const SandboxedWorkerProcess&) = delete;
    SandboxedWorkerProcess(SandboxedWorkerProcess&& other) noexcept;
    SandboxedWorkerProcess& operator=(SandboxedWorkerProcess&& other) noexcept;

    [[nodiscard]] bool valid() const noexcept { return process_handle_ != nullptr; }
    [[nodiscard]] HANDLE process_handle() const noexcept { return process_handle_; }
    [[nodiscard]] HANDLE job_handle() const noexcept { return job_handle_; }
    [[nodiscard]] DWORD pid() const noexcept { return pid_; }
    [[nodiscard]] uint32_t integrity_rid() const noexcept { return integrity_rid_; }

    // Waits briefly for clean exit, otherwise terminates via Job/TerminateProcess, and closes handles.
    void close(uint32_t graceful_wait_ms = 0u) noexcept;

    // Immediately terminates the child process (used by crash-recovery tests and fail-closed aborts).
    [[nodiscard]] bool terminate_now(UINT exit_code = 1u) noexcept;

private:
    HANDLE process_handle_ = nullptr;
    HANDLE job_handle_ = nullptr;
    DWORD pid_ = 0u;
    uint32_t integrity_rid_ = 0u;
};

// Resolves qiv_gpu_worker.exe beside the current executable (or in the sibling build directory).
[[nodiscard]] std::filesystem::path resolve_gpu_worker_exe_path();

// Spawns qiv_gpu_worker.exe suspended under a Low-IL Restricted Token + Job Object + Win32
// process mitigations, assigns the Job before resuming the main thread (zero unsandboxed window).
[[nodiscard]] std::expected<SandboxedWorkerProcess, std::string> launch_sandboxed_gpu_worker(
    const SandboxLaunchOptions& opts);

} // namespace qiv::gpu_worker

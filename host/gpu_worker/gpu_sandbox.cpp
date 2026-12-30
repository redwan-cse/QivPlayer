// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "gpu_worker/gpu_sandbox.hpp"

#include <sddl.h>

#include <array>
#include <cstdio>
#include <cstring>
#include <utility>
#include <vector>

namespace qiv::gpu_worker {

namespace {

std::string format_win32_err(const char* step, DWORD err) {
    char buf[192]{};
    std::snprintf(buf, sizeof(buf), "%s failed (Win32 error %lu)", step, static_cast<unsigned long>(err));
    return std::string(buf);
}

struct ScopedHandle {
    HANDLE h = nullptr;
    ScopedHandle() noexcept = default;
    explicit ScopedHandle(HANDLE handle) noexcept : h(handle) {}
    ~ScopedHandle() {
        reset();
    }
    ScopedHandle(const ScopedHandle&) = delete;
    ScopedHandle& operator=(const ScopedHandle&) = delete;
    ScopedHandle(ScopedHandle&& other) noexcept : h(std::exchange(other.h, nullptr)) {}
    ScopedHandle& operator=(ScopedHandle&& other) noexcept {
        if (this != &other) {
            reset(std::exchange(other.h, nullptr));
        }
        return *this;
    }
    void reset(HANDLE next = nullptr) noexcept {
        if (h != nullptr && h != INVALID_HANDLE_VALUE) {
            CloseHandle(h);
        }
        h = next;
    }
    [[nodiscard]] HANDLE release() noexcept { return std::exchange(h, nullptr); }
};

struct ScopedAttrList {
    std::vector<uint8_t> storage;
    LPPROC_THREAD_ATTRIBUTE_LIST list = nullptr;
    ~ScopedAttrList() {
        if (list != nullptr) {
            DeleteProcThreadAttributeList(list);
            list = nullptr;
        }
    }
};

std::expected<ScopedHandle, std::string> build_low_il_restricted_token() {
    ScopedHandle base_tok;
    if (OpenProcessToken(
            GetCurrentProcess(),
            TOKEN_DUPLICATE | TOKEN_ASSIGN_PRIMARY | TOKEN_QUERY | TOKEN_ADJUST_DEFAULT | TOKEN_ADJUST_SESSIONID,
            &base_tok.h) == FALSE) {
        return std::unexpected(format_win32_err("OpenProcessToken(sandbox)", GetLastError()));
    }

    // Deny built-in Administrators group if present while stripping all non-essential privileges.
    std::array<uint8_t, SECURITY_MAX_SID_SIZE> admin_sid_buf{};
    DWORD admin_sid_sz = static_cast<DWORD>(admin_sid_buf.size());
    SID_AND_ATTRIBUTES disable_sids[1]{};
    DWORD disable_count = 0u;
    if (CreateWellKnownSid(WinBuiltinAdministratorsSid, nullptr, admin_sid_buf.data(), &admin_sid_sz) != FALSE) {
        disable_sids[0].Sid = admin_sid_buf.data();
        disable_sids[0].Attributes = 0u;
        disable_count = 1u;
    }

    ScopedHandle restricted_tok;
    if (CreateRestrictedToken(
            base_tok.h,
            DISABLE_MAX_PRIVILEGE,
            disable_count,
            disable_count > 0u ? disable_sids : nullptr,
            0u,
            nullptr,
            0u,
            nullptr,
            &restricted_tok.h) == FALSE) {
        return std::unexpected(format_win32_err("CreateRestrictedToken(sandbox)", GetLastError()));
    }

    std::array<uint8_t, SECURITY_MAX_SID_SIZE> low_sid_buf{};
    DWORD low_sid_sz = static_cast<DWORD>(low_sid_buf.size());
    if (CreateWellKnownSid(WinLowLabelSid, nullptr, low_sid_buf.data(), &low_sid_sz) == FALSE) {
        return std::unexpected(format_win32_err("CreateWellKnownSid(WinLowLabelSid)", GetLastError()));
    }

    TOKEN_MANDATORY_LABEL tml{};
    tml.Label.Sid = low_sid_buf.data();
    tml.Label.Attributes = SE_GROUP_INTEGRITY;
    const DWORD tml_size = static_cast<DWORD>(sizeof(TOKEN_MANDATORY_LABEL) + GetLengthSid(low_sid_buf.data()));
    if (SetTokenInformation(restricted_tok.h, TokenIntegrityLevel, &tml, tml_size) == FALSE) {
        return std::unexpected(format_win32_err("SetTokenInformation(LowIL)", GetLastError()));
    }

    return restricted_tok;
}

std::expected<ScopedHandle, std::string> build_worker_job_object(uint64_t memory_limit_bytes, bool apply_ui_limits) {
    ScopedHandle job(CreateJobObjectW(nullptr, nullptr));
    if (job.h == nullptr) {
        return std::unexpected(format_win32_err("CreateJobObjectW(gpu_worker)", GetLastError()));
    }

    JOBOBJECT_EXTENDED_LIMIT_INFORMATION ext{};
    ext.BasicLimitInformation.LimitFlags =
        JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE |
        JOB_OBJECT_LIMIT_ACTIVE_PROCESS;
    ext.BasicLimitInformation.ActiveProcessLimit = 1u;
    if (memory_limit_bytes > 0ULL) {
        ext.BasicLimitInformation.LimitFlags |= JOB_OBJECT_LIMIT_JOB_MEMORY;
        ext.JobMemoryLimit = static_cast<SIZE_T>(memory_limit_bytes);
    }
    if (SetInformationJobObject(
            job.h, JobObjectExtendedLimitInformation, &ext, sizeof(ext)) == FALSE) {
        return std::unexpected(format_win32_err("SetInformationJobObject(ExtendedLimit)", GetLastError()));
    }

    if (apply_ui_limits) {
        JOBOBJECT_BASIC_UI_RESTRICTIONS ui{};
        ui.UIRestrictionsClass =
            JOB_OBJECT_UILIMIT_DESKTOP |
            JOB_OBJECT_UILIMIT_DISPLAYSETTINGS |
            JOB_OBJECT_UILIMIT_EXITWINDOWS |
            JOB_OBJECT_UILIMIT_GLOBALATOMS |
            JOB_OBJECT_UILIMIT_HANDLES |
            JOB_OBJECT_UILIMIT_READCLIPBOARD |
            JOB_OBJECT_UILIMIT_SYSTEMPARAMETERS |
            JOB_OBJECT_UILIMIT_WRITECLIPBOARD;
        if (SetInformationJobObject(
                job.h, JobObjectBasicUIRestrictions, &ui, sizeof(ui)) == FALSE) {
            return std::unexpected(format_win32_err("SetInformationJobObject(BasicUIRestrictions)", GetLastError()));
        }
    }

    return job;
}

std::wstring quote_arg(const std::wstring& s) {
    std::wstring out;
    out.push_back(L'"');
    size_t backslashes = 0u;
    for (wchar_t ch : s) {
        if (ch == L'\\') {
            ++backslashes;
        } else if (ch == L'"') {
            out.append(backslashes * 2u + 1u, L'\\');
            out.push_back(L'"');
            backslashes = 0u;
        } else {
            out.append(backslashes, L'\\');
            backslashes = 0u;
            out.push_back(ch);
        }
    }
    out.append(backslashes * 2u, L'\\');
    out.push_back(L'"');
    return out;
}

} // namespace

SandboxedWorkerProcess::SandboxedWorkerProcess(
    HANDLE process_handle,
    HANDLE job_handle,
    DWORD pid,
    uint32_t integrity_rid) noexcept
    : process_handle_(process_handle),
      job_handle_(job_handle),
      pid_(pid),
      integrity_rid_(integrity_rid) {}

SandboxedWorkerProcess::~SandboxedWorkerProcess() {
    close(0u);
}

SandboxedWorkerProcess::SandboxedWorkerProcess(SandboxedWorkerProcess&& other) noexcept
    : process_handle_(std::exchange(other.process_handle_, nullptr)),
      job_handle_(std::exchange(other.job_handle_, nullptr)),
      pid_(std::exchange(other.pid_, 0u)),
      integrity_rid_(std::exchange(other.integrity_rid_, 0u)) {}

SandboxedWorkerProcess& SandboxedWorkerProcess::operator=(SandboxedWorkerProcess&& other) noexcept {
    if (this != &other) {
        close(0u);
        process_handle_ = std::exchange(other.process_handle_, nullptr);
        job_handle_ = std::exchange(other.job_handle_, nullptr);
        pid_ = std::exchange(other.pid_, 0u);
        integrity_rid_ = std::exchange(other.integrity_rid_, 0u);
    }
    return *this;
}

void SandboxedWorkerProcess::close(uint32_t graceful_wait_ms) noexcept {
    if (process_handle_ != nullptr) {
        if (graceful_wait_ms > 0u) {
            (void)WaitForSingleObject(process_handle_, graceful_wait_ms);
        }
        if (WaitForSingleObject(process_handle_, 0u) != WAIT_OBJECT_0) {
            if (job_handle_ != nullptr) {
                (void)TerminateJobObject(job_handle_, 1u);
            } else {
                (void)TerminateProcess(process_handle_, 1u);
            }
            (void)WaitForSingleObject(process_handle_, 2000u);
        }
        CloseHandle(process_handle_);
        process_handle_ = nullptr;
    }
    if (job_handle_ != nullptr) {
        CloseHandle(job_handle_);
        job_handle_ = nullptr;
    }
    pid_ = 0u;
    integrity_rid_ = 0u;
}

bool SandboxedWorkerProcess::terminate_now(UINT exit_code) noexcept {
    if (process_handle_ == nullptr) {
        return false;
    }
    return TerminateProcess(process_handle_, exit_code) != FALSE;
}

std::filesystem::path resolve_gpu_worker_exe_path() {
    wchar_t exe_buf[MAX_PATH]{};
    const DWORD n = GetModuleFileNameW(nullptr, exe_buf, MAX_PATH);
    if (n == 0u || n >= MAX_PATH) {
        return {};
    }
    std::error_code ec;
    const std::filesystem::path self_dir = std::filesystem::path(exe_buf).parent_path();
    const std::filesystem::path sibling = self_dir / L"qiv_gpu_worker.exe";
    if (std::filesystem::is_regular_file(sibling, ec)) {
        return sibling;
    }
    const std::filesystem::path build_root = self_dir.parent_path().parent_path();
    const std::filesystem::path alt = build_root / L"host" / L"gpu_worker" / L"qiv_gpu_worker.exe";
    if (std::filesystem::is_regular_file(alt, ec)) {
        return alt;
    }
    return {};
}

std::expected<SandboxedWorkerProcess, std::string> launch_sandboxed_gpu_worker(
    const SandboxLaunchOptions& opts) {
    const std::filesystem::path exe_path =
        opts.worker_exe_path.empty() ? resolve_gpu_worker_exe_path() : opts.worker_exe_path;
    std::error_code ec;
    if (exe_path.empty() || !std::filesystem::is_regular_file(exe_path, ec)) {
        return std::unexpected("qiv_gpu_worker.exe not found at " + exe_path.string());
    }
    if (opts.pipe_name.empty()) {
        return std::unexpected("launch_sandboxed_gpu_worker: empty pipe_name");
    }

    auto job_res = build_worker_job_object(opts.job_memory_limit_bytes, opts.enable_sandbox);
    if (!job_res.has_value()) {
        return std::unexpected(job_res.error());
    }
    ScopedHandle job = std::move(*job_res);

    std::wstring cmd = quote_arg(exe_path.wstring()) + L" --pipe " + quote_arg(opts.pipe_name);
    std::vector<wchar_t> cmd_mut(cmd.begin(), cmd.end());
    cmd_mut.push_back(L'\0');
    const std::wstring cwd = exe_path.parent_path().wstring();

    STARTUPINFOEXW siex{};
    siex.StartupInfo.cb = sizeof(siex);
    ScopedAttrList attr_list;
    DWORD64 mitigation_policy = 0ULL;
    DWORD child_policy = 0u;
    // DETACHED_PROCESS prevents kernelbase.dll from spawning conhost.exe inside the
    // ActiveProcessLimit=1 Job Object (which otherwise fails DllMain with 0xC0000142).
    DWORD creation_flags = CREATE_SUSPENDED | DETACHED_PROCESS;

    if (opts.enable_sandbox) {
        mitigation_policy =
            PROCESS_CREATION_MITIGATION_POLICY_DEP_ENABLE |
            PROCESS_CREATION_MITIGATION_POLICY_DEP_ATL_THUNK_ENABLE |
            PROCESS_CREATION_MITIGATION_POLICY_SEHOP_ENABLE |
            PROCESS_CREATION_MITIGATION_POLICY_FORCE_RELOCATE_IMAGES_ALWAYS_ON_REQ_RELOCS |
            PROCESS_CREATION_MITIGATION_POLICY_HEAP_TERMINATE_ALWAYS_ON |
            PROCESS_CREATION_MITIGATION_POLICY_BOTTOM_UP_ASLR_ALWAYS_ON |
            PROCESS_CREATION_MITIGATION_POLICY_HIGH_ENTROPY_ASLR_ALWAYS_ON |
            PROCESS_CREATION_MITIGATION_POLICY_EXTENSION_POINT_DISABLE_ALWAYS_ON |
            PROCESS_CREATION_MITIGATION_POLICY_IMAGE_LOAD_NO_REMOTE_ALWAYS_ON |
            PROCESS_CREATION_MITIGATION_POLICY_IMAGE_LOAD_NO_LOW_LABEL_ALWAYS_ON;

        DWORD attr_count = 1u;
#ifdef PROC_THREAD_ATTRIBUTE_CHILD_PROCESS_POLICY
        child_policy = PROCESS_CREATION_CHILD_PROCESS_RESTRICTED;
        attr_count = 2u;
#endif
        SIZE_T list_bytes = 0u;
        (void)InitializeProcThreadAttributeList(nullptr, attr_count, 0u, &list_bytes);
        if (list_bytes == 0u) {
            return std::unexpected(format_win32_err("InitializeProcThreadAttributeList(size)", GetLastError()));
        }
        attr_list.storage.resize(list_bytes);
        attr_list.list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_list.storage.data());
        if (InitializeProcThreadAttributeList(attr_list.list, attr_count, 0u, &list_bytes) == FALSE) {
            attr_list.list = nullptr;
            return std::unexpected(format_win32_err("InitializeProcThreadAttributeList", GetLastError()));
        }
        if (UpdateProcThreadAttribute(
                attr_list.list,
                0u,
                PROC_THREAD_ATTRIBUTE_MITIGATION_POLICY,
                &mitigation_policy,
                sizeof(mitigation_policy),
                nullptr,
                nullptr) == FALSE) {
            return std::unexpected(format_win32_err("UpdateProcThreadAttribute(MitigationPolicy)", GetLastError()));
        }
#ifdef PROC_THREAD_ATTRIBUTE_CHILD_PROCESS_POLICY
        if (UpdateProcThreadAttribute(
                attr_list.list,
                0u,
                PROC_THREAD_ATTRIBUTE_CHILD_PROCESS_POLICY,
                &child_policy,
                sizeof(child_policy),
                nullptr,
                nullptr) == FALSE) {
            return std::unexpected(format_win32_err("UpdateProcThreadAttribute(ChildProcessPolicy)", GetLastError()));
        }
#endif
        siex.lpAttributeList = attr_list.list;
        creation_flags |= EXTENDED_STARTUPINFO_PRESENT;
    }

    PROCESS_INFORMATION pi{};
    uint32_t integrity_rid = static_cast<uint32_t>(SECURITY_MANDATORY_MEDIUM_RID);
    if (opts.enable_sandbox) {
        auto tok_res = build_low_il_restricted_token();
        if (!tok_res.has_value()) {
            return std::unexpected(tok_res.error());
        }
        ScopedHandle restricted_tok = std::move(*tok_res);
        if (CreateProcessAsUserW(
                restricted_tok.h,
                exe_path.c_str(),
                cmd_mut.data(),
                nullptr,
                nullptr,
                FALSE,
                creation_flags,
                nullptr,
                cwd.c_str(),
                &siex.StartupInfo,
                &pi) == FALSE) {
            return std::unexpected(format_win32_err("CreateProcessAsUserW(qiv_gpu_worker)", GetLastError()));
        }
        integrity_rid = static_cast<uint32_t>(SECURITY_MANDATORY_LOW_RID);
    } else {
        if (CreateProcessW(
                exe_path.c_str(),
                cmd_mut.data(),
                nullptr,
                nullptr,
                FALSE,
                creation_flags,
                nullptr,
                cwd.c_str(),
                &siex.StartupInfo,
                &pi) == FALSE) {
            return std::unexpected(format_win32_err("CreateProcessW(qiv_gpu_worker)", GetLastError()));
        }
    }

    ScopedHandle proc_h(pi.hProcess);
    ScopedHandle thr_h(pi.hThread);

    // Assign Job Object strictly BEFORE resuming the worker main thread (zero unsandboxed window).
    if (AssignProcessToJobObject(job.h, proc_h.h) == FALSE) {
        const DWORD err = GetLastError();
        (void)TerminateProcess(proc_h.h, 1u);
        return std::unexpected(format_win32_err("AssignProcessToJobObject(qiv_gpu_worker)", err));
    }

    if (ResumeThread(thr_h.h) == static_cast<DWORD>(-1)) {
        const DWORD err = GetLastError();
        (void)TerminateJobObject(job.h, 1u);
        return std::unexpected(format_win32_err("ResumeThread(qiv_gpu_worker)", err));
    }

    return SandboxedWorkerProcess(proc_h.release(), job.release(), pi.dwProcessId, integrity_rid);
}

} // namespace qiv::gpu_worker

// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "gpu_worker/worker_runtime.hpp"

#include <qiv/abi/qiv_asg_abi.h>
#include <qiv/abi/qiv_ring.h>
#include <qiv/gfx/gpu_worker_ipc_wire.hpp>
#include "devices/qiv_asg.hpp"
#include "gfx/angle_backend.hpp"
#include "gfx/gfx_backend_choice.hpp"
#include "gfx/shader_disk_cache.hpp"
#include "gfx/vulkan_backend.hpp"

#include <Windows.h>
#include <d3d11_4.h>
#include <dxgi1_2.h>
#include <knownfolders.h>
#include <shlobj.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace qiv::gpu_worker {

namespace {

Microsoft::WRL::ComPtr<ID3D11Device> create_worker_d3d11_device_for_luid(
    LUID target_luid,
    Microsoft::WRL::ComPtr<ID3D11DeviceContext>& out_ctx,
    LUID& out_actual_luid) {
    Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || !factory) {
        return nullptr;
    }

    const bool require_exact_luid = (target_luid.LowPart != 0u || target_luid.HighPart != 0);
    bool matched_luid = false;
    Microsoft::WRL::ComPtr<IDXGIAdapter1> chosen;
    for (UINT idx = 0u;; ++idx) {
        Microsoft::WRL::ComPtr<IDXGIAdapter1> cand;
        if (factory->EnumAdapters1(idx, &cand) == DXGI_ERROR_NOT_FOUND) {
            break;
        }
        DXGI_ADAPTER_DESC1 desc{};
        if (FAILED(cand->GetDesc1(&desc))) {
            continue;
        }
        if (require_exact_luid &&
            desc.AdapterLuid.LowPart == target_luid.LowPart &&
            desc.AdapterLuid.HighPart == target_luid.HighPart) {
            chosen = cand;
            out_actual_luid = desc.AdapterLuid;
            matched_luid = true;
            break;
        }
        if (!require_exact_luid && !chosen && (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0u) {
            chosen = cand;
            out_actual_luid = desc.AdapterLuid;
        }
    }
    if (require_exact_luid && !matched_luid) {
        return nullptr;
    }

    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    D3D_FEATURE_LEVEL got = D3D_FEATURE_LEVEL_11_0;
    Microsoft::WRL::ComPtr<ID3D11Device> dev;
    const HRESULT hr = D3D11CreateDevice(
        chosen.Get(),
        chosen ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE,
        nullptr,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT,
        levels,
        static_cast<UINT>(std::size(levels)),
        D3D11_SDK_VERSION,
        &dev,
        &got,
        &out_ctx);
    if (FAILED(hr) || !dev) {
        return nullptr;
    }
    Microsoft::WRL::ComPtr<ID3D11Multithread> mt;
    if (SUCCEEDED(dev.As(&mt)) && mt) {
        mt->SetMultithreadProtected(TRUE);
    }
    if (out_actual_luid.LowPart == 0u && out_actual_luid.HighPart == 0) {
        Microsoft::WRL::ComPtr<IDXGIDevice> ddev;
        Microsoft::WRL::ComPtr<IDXGIAdapter> ad;
        DXGI_ADAPTER_DESC d{};
        if (SUCCEEDED(dev.As(&ddev)) && SUCCEEDED(ddev->GetAdapter(&ad)) && SUCCEEDED(ad->GetDesc(&d))) {
            out_actual_luid = d.AdapterLuid;
        }
    }
    return dev;
}

SandboxSelfTestRspPayload run_sandbox_self_test(uint32_t parent_pid, bool gpu_init_ok) noexcept {
    SandboxSelfTestRspPayload out{};
    out.gpu_init_ok = gpu_init_ok ? 1u : 0u;

    // 1. Query token Integrity Level RID (Low IL == 0x1000).
    HANDLE tok = nullptr;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok) != FALSE) {
        DWORD needed = 0u;
        (void)GetTokenInformation(tok, TokenIntegrityLevel, nullptr, 0u, &needed);
        if (needed > 0u && needed <= 4096u) {
            std::vector<uint8_t> buf(needed);
            if (GetTokenInformation(tok, TokenIntegrityLevel, buf.data(), needed, &needed) != FALSE) {
                auto* tml = reinterpret_cast<TOKEN_MANDATORY_LABEL*>(buf.data());
                if (tml->Label.Sid != nullptr && IsValidSid(tml->Label.Sid)) {
                    const PUCHAR cnt = GetSidSubAuthorityCount(tml->Label.Sid);
                    if (cnt != nullptr && *cnt > 0u) {
                        out.integrity_rid = *GetSidSubAuthority(tml->Label.Sid, static_cast<DWORD>(*cnt - 1u));
                    }
                }
            }
        }
        CloseHandle(tok);
    }

    // 2. Verify child process creation is blocked.
    {
        wchar_t cmd[] = L"cmd.exe /c exit 0";
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        if (CreateProcessW(nullptr, cmd, nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi) != FALSE) {
            (void)TerminateProcess(pi.hProcess, 1u);
            CloseHandle(pi.hProcess);
            CloseHandle(pi.hThread);
            out.spawn_blocked = 0u;
        } else {
            out.spawn_blocked = 1u;
        }
    }

    // 3. Verify writing to Medium-IL LocalAppData\QivPlayer is denied (No-Write-Up).
    // Resolve via SHGetKnownFolderPath instead of %LOCALAPPDATA% env var (immune to CWE-22 taint).
    {
        PWSTR known_local_app = nullptr;
        const HRESULT kfr = SHGetKnownFolderPath(
            FOLDERID_LocalAppData, KF_FLAG_DONT_VERIFY, nullptr, &known_local_app);
        if (SUCCEEDED(kfr) && known_local_app != nullptr) {
            const std::wstring base(known_local_app);
            CoTaskMemFree(known_local_app);
            if (!base.empty() && base.find(L"..") == std::wstring::npos) {
                const std::wstring probe = base + L"\\QivPlayer\\qiv_sandbox_probe.tmp";
                HANDLE fh = CreateFileW(
                    probe.c_str(), GENERIC_WRITE, 0u, nullptr, CREATE_ALWAYS,
                    FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
                if (fh != INVALID_HANDLE_VALUE) {
                    CloseHandle(fh);
                    out.fs_write_blocked = 0u;
                } else {
                    out.fs_write_blocked = 1u;
                }
            } else {
                out.fs_write_blocked = 1u;
            }
        } else {
            if (known_local_app != nullptr) {
                CoTaskMemFree(known_local_app);
            }
            out.fs_write_blocked = 1u;
        }
    }

    // 4. Verify opening parent qivplayer.exe with PROCESS_VM_READ is denied.
    if (parent_pid != 0u) {
        HANDLE ph = OpenProcess(PROCESS_VM_READ, FALSE, parent_pid);
        if (ph != nullptr) {
            CloseHandle(ph);
            out.parent_open_blocked = 0u;
        } else {
            out.parent_open_blocked = 1u;
        }
    } else {
        out.parent_open_blocked = 1u;
    }

    return out;
}

class WorkerSessionHost {
public:
    explicit WorkerSessionHost(GpuIpcPipe pipe) noexcept : pipe_(std::move(pipe)) {}

    ~WorkerSessionHost() {
        shutdown_all();
        if (stop_event_ != nullptr) {
            CloseHandle(stop_event_);
            stop_event_ = nullptr;
        }
    }

    [[nodiscard]] int run() noexcept {
        stop_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (stop_event_ == nullptr) {
            return 2;
        }

        // Dedicated reader thread routes responses (PresentRingInitAck, BlobCache*Rsp) to waiting
        // RPC callers while queueing host->worker control requests for the main thread, preventing
        // any single-pipe self-deadlock.
        reader_thread_ = std::thread([this]() { reader_loop(); });

        control_loop();

        stop_flag_.store(true, std::memory_order_release);
        SetEvent(stop_event_);
        // Join reader_thread_ BEFORE closing pipe_ so no thread holds a live
        // overlapped ReadFile/CancelIoEx on the handle while it is closed.
        if (reader_thread_.joinable()) {
            reader_thread_.join();
        }
        pipe_.close();
        shutdown_all();
        return clean_shutdown_.load(std::memory_order_acquire) ? 0 : 1;
    }

    // Worker -> Host synchronous RPC helper used by brokered cache and PresentRingInit.
    [[nodiscard]] bool send_rpc_and_wait(
        GpuIpcOpcode req_op,
        std::span<const std::byte> body,
        GpuIpcOpcode expected_rsp_op,
        std::vector<uint8_t>& out_rsp_body,
        uint32_t timeout_ms = 5000u) noexcept {
        if (stop_flag_.load(std::memory_order_acquire)) {
            return false;
        }
        const uint64_t req_id = next_worker_req_id_.fetch_add(1ULL, std::memory_order_relaxed);
        auto waiter = std::make_shared<PendingRpc>();
        {
            std::lock_guard lock(rpc_mu_);
            pending_rpcs_[req_id] = waiter;
        }

        const bool sent = send_message(req_op, req_id, body, timeout_ms);
        if (!sent) {
            std::lock_guard lock(rpc_mu_);
            pending_rpcs_.erase(req_id);
            return false;
        }

        std::unique_lock lock(waiter->mu);
        const bool got = waiter->cv.wait_for(
            lock,
            std::chrono::milliseconds(timeout_ms),
            [&]() { return waiter->done || stop_flag_.load(std::memory_order_acquire); });
        {
            std::lock_guard rlock(rpc_mu_);
            pending_rpcs_.erase(req_id);
        }
        if (!got || !waiter->done || waiter->rsp_opcode != static_cast<uint32_t>(expected_rsp_op)) {
            return false;
        }
        out_rsp_body = std::move(waiter->rsp_body);
        return true;
    }

    [[nodiscard]] bool send_message(
        GpuIpcOpcode opcode,
        uint64_t req_id,
        std::span<const std::byte> body,
        uint32_t timeout_ms = 3000u) noexcept {
        std::lock_guard lock(send_mu_);
        return pipe_.write_message(opcode, req_id, body, stop_event_, timeout_ms);
    }

private:
    class IpcBrokeredBlobCache final : public qiv::gfx::IBlobCacheStore {
    public:
        explicit IpcBrokeredBlobCache(WorkerSessionHost& host) noexcept : host_(host) {}

        bool put(std::span<const uint8_t> key, std::span<const uint8_t> value) noexcept override {
            auto payload = encode_blob_kv_payload(key, value);
            if (payload.empty()) {
                return false;
            }
            std::vector<uint8_t> rsp;
            if (!host_.send_rpc_and_wait(
                    GpuIpcOpcode::BlobCachePutReq,
                    std::as_bytes(std::span<const uint8_t>(payload)),
                    GpuIpcOpcode::BlobCachePutRsp,
                    rsp,
                    3000u)) {
                return false;
            }
            if (rsp.size() == 4u && rsp[0] != 0u) {
                puts_.fetch_add(1ULL, std::memory_order_relaxed);
                return true;
            }
            return false;
        }

        size_t get(std::span<const uint8_t> key, std::span<uint8_t> out_value) noexcept override {
            auto payload = encode_blob_kv_payload(key, {});
            if (payload.empty()) {
                return 0u;
            }
            std::vector<uint8_t> rsp;
            if (!host_.send_rpc_and_wait(
                    GpuIpcOpcode::BlobCacheGetReq,
                    std::as_bytes(std::span<const uint8_t>(payload)),
                    GpuIpcOpcode::BlobCacheGetRsp,
                    rsp,
                    3000u) ||
                rsp.size() < 4u) {
                misses_.fetch_add(1ULL, std::memory_order_relaxed);
                return 0u;
            }
            uint32_t stored_len = 0u;
            std::memcpy(&stored_len, rsp.data(), 4u);
            if (stored_len == 0u || rsp.size() < 4u + static_cast<size_t>(stored_len)) {
                misses_.fetch_add(1ULL, std::memory_order_relaxed);
                return 0u;
            }
            if (!out_value.empty() && out_value.size() >= stored_len) {
                std::memcpy(out_value.data(), rsp.data() + 4u, stored_len);
                hits_.fetch_add(1ULL, std::memory_order_relaxed);
            }
            return stored_len;
        }

        std::vector<uint8_t> load_named_blob(std::string_view name, size_t max_bytes) noexcept override {
            const uint32_t cap = static_cast<uint32_t>(std::min<size_t>(max_bytes, kMaxBlobValueBytes));
            auto payload = encode_named_blob_payload(name, cap, {});
            if (payload.empty()) {
                return {};
            }
            std::vector<uint8_t> rsp;
            if (!host_.send_rpc_and_wait(
                    GpuIpcOpcode::BlobCacheLoadNamedReq,
                    std::as_bytes(std::span<const uint8_t>(payload)),
                    GpuIpcOpcode::BlobCacheLoadNamedRsp,
                    rsp,
                    5000u)) {
                return {};
            }
            return rsp;
        }

        bool save_named_blob(std::string_view name, std::span<const uint8_t> data) noexcept override {
            auto payload = encode_named_blob_payload(name, 0u, data);
            if (payload.empty()) {
                return false;
            }
            std::vector<uint8_t> rsp;
            if (!host_.send_rpc_and_wait(
                    GpuIpcOpcode::BlobCacheSaveNamedReq,
                    std::as_bytes(std::span<const uint8_t>(payload)),
                    GpuIpcOpcode::BlobCacheSaveNamedRsp,
                    rsp,
                    5000u)) {
                return false;
            }
            return rsp.size() == 4u && rsp[0] != 0u;
        }

        uint64_t hit_count() const noexcept override { return hits_.load(std::memory_order_acquire); }
        uint64_t miss_count() const noexcept override { return misses_.load(std::memory_order_acquire); }
        uint64_t put_count() const noexcept override { return puts_.load(std::memory_order_acquire); }
        uint64_t total_bytes() const noexcept override { return 0ULL; }

    private:
        WorkerSessionHost& host_;
        std::atomic<uint64_t> hits_{0ULL};
        std::atomic<uint64_t> misses_{0ULL};
        std::atomic<uint64_t> puts_{0ULL};
    };

    struct PendingRpc {
        std::mutex mu;
        std::condition_variable cv;
        bool done = false;
        uint32_t rsp_opcode = 0u;
        std::vector<uint8_t> rsp_body;
    };

    struct QueuedRequest {
        GpuIpcHeader hdr{};
        std::vector<uint8_t> body;
    };

    struct PresentRingSlot {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
        Microsoft::WRL::ComPtr<IDXGIKeyedMutex> keyed_mutex;
        HANDLE shared_nt_handle = nullptr;
    };

    struct WorkerContext {
        uint32_t ctx_id = 0u;
        HANDLE section_handle = nullptr;
        HANDLE wake_event = nullptr;
        void* mapped_view = nullptr;
        std::atomic<bool> stop_flag{false};
        std::unique_ptr<qiv::devices::IAsgContextHandler> handler;
        std::unique_ptr<qiv::devices::AsgContextChannel> channel;
        std::thread thread;
    };

    void release_present_ring_locked() noexcept {
        for (auto& s : present_ring_) {
            if (s.shared_nt_handle != nullptr) {
                CloseHandle(s.shared_nt_handle);
                s.shared_nt_handle = nullptr;
            }
            s.keyed_mutex.Reset();
            s.texture.Reset();
        }
        present_width_ = 0u;
        present_height_ = 0u;
    }

    bool ensure_present_ring_locked(uint32_t width, uint32_t height) noexcept {
        if (!d3d_device_ || width == 0u || height == 0u || width > 16384u || height > 16384u) {
            return false;
        }
        if (present_width_ == width && present_height_ == height && present_ring_[0].texture) {
            return true;
        }

        std::array<PresentRingSlot, 3> next{};
        PresentRingInitPayload init_pkt{};
        init_pkt.surface_gen = present_gen_ + 1u;
        init_pkt.width = width;
        init_pkt.height = height;

        D3D11_TEXTURE2D_DESC td{};
        td.Width = width;
        td.Height = height;
        td.MipLevels = 1u;
        td.ArraySize = 1u;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        td.SampleDesc.Count = 1u;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        td.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;

        for (size_t i = 0; i < 3u; ++i) {
            if (FAILED(d3d_device_->CreateTexture2D(&td, nullptr, &next[i].texture)) || !next[i].texture) {
                for (auto& s : next) {
                    if (s.shared_nt_handle != nullptr) {
                        CloseHandle(s.shared_nt_handle);
                    }
                }
                return false;
            }
            if (FAILED(next[i].texture.As(&next[i].keyed_mutex)) || !next[i].keyed_mutex) {
                for (auto& s : next) {
                    if (s.shared_nt_handle != nullptr) {
                        CloseHandle(s.shared_nt_handle);
                    }
                }
                return false;
            }
            Microsoft::WRL::ComPtr<IDXGIResource1> res1;
            HANDLE nt_h = nullptr;
            if (FAILED(next[i].texture.As(&res1)) ||
                FAILED(res1->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ, nullptr, &nt_h)) ||
                nt_h == nullptr) {
                for (auto& s : next) {
                    if (s.shared_nt_handle != nullptr) {
                        CloseHandle(s.shared_nt_handle);
                    }
                }
                return false;
            }
            next[i].shared_nt_handle = nt_h;
            init_pkt.worker_nt_handles[i] = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(nt_h));
        }

        // Send PresentRingInit and wait for host to duplicate handles before replacing old ring.
        std::vector<uint8_t> ack_body;
        if (!send_rpc_and_wait(
                GpuIpcOpcode::PresentRingInit,
                std::as_bytes(std::span<const PresentRingInitPayload, 1>(&init_pkt, 1)),
                GpuIpcOpcode::PresentRingInitAck,
                ack_body,
                5000u)) {
            for (auto& s : next) {
                if (s.shared_nt_handle != nullptr) {
                    CloseHandle(s.shared_nt_handle);
                }
            }
            return false;
        }
        PresentRingInitAckPayload ack{};
        if (!decode_gpu_ipc_pod(ack_body, ack) || ack.status != 0u || ack.surface_gen != init_pkt.surface_gen) {
            for (auto& s : next) {
                if (s.shared_nt_handle != nullptr) {
                    CloseHandle(s.shared_nt_handle);
                }
            }
            return false;
        }

        release_present_ring_locked();
        present_ring_ = std::move(next);
        present_gen_ = init_pkt.surface_gen;
        present_width_ = width;
        present_height_ = height;
        present_next_slot_ = 0u;
        return true;
    }

    void on_frame_published(const qiv::gfx::PublishedFrame& frame) noexcept {
        if (!frame.texture || frame.width == 0u || frame.height == 0u || !d3d_context_) {
            return;
        }
        FrameReadyPayload ready{};
        {
            std::lock_guard lock(present_mu_);
            if (!ensure_present_ring_locked(frame.width, frame.height)) {
                return;
            }
            uint32_t chosen = 3u;
            for (uint32_t tries = 0u; tries < 3u; ++tries) {
                const uint32_t idx = (present_next_slot_ + tries) % 3u;
                if (present_ring_[idx].keyed_mutex &&
                    present_ring_[idx].keyed_mutex->AcquireSync(0u, 0u) == S_OK) {
                    chosen = idx;
                    break;
                }
            }
            if (chosen >= 3u) {
                return; // Non-blocking S2.7: drop frame instead of stalling worker if UI holds all slots.
            }
            bool src_locked = false;
            if (frame.keyed_mutex) {
                if (frame.keyed_mutex->AcquireSync(0u, 16u) != S_OK) {
                    (void)present_ring_[chosen].keyed_mutex->ReleaseSync(0u);
                    return;
                }
                src_locked = true;
            }
            d3d_context_->CopyResource(present_ring_[chosen].texture.Get(), frame.texture.Get());
            d3d_context_->Flush();
            if (src_locked) {
                (void)frame.keyed_mutex->ReleaseSync(0u);
            }
            (void)present_ring_[chosen].keyed_mutex->ReleaseSync(0u);

            present_next_slot_ = (chosen + 1u) % 3u;
            ready.surface_gen = present_gen_;
            ready.slot_idx = chosen;
            ready.width = frame.width;
            ready.height = frame.height;
            ready.y_inverted = frame.y_inverted ? 1u : 0u;
            ready.frame_seq = frame.frame_seq;
        }
        (void)send_message(
            GpuIpcOpcode::FrameReady,
            0ULL,
            std::as_bytes(std::span<const FrameReadyPayload, 1>(&ready, 1)),
            1000u);
    }

    void reader_loop() noexcept {
        while (!stop_flag_.load(std::memory_order_acquire)) {
            GpuIpcHeader hdr{};
            std::vector<uint8_t> body;
            if (!pipe_.read_message(hdr, body, stop_event_, INFINITE)) {
                break;
            }
            const auto op = static_cast<GpuIpcOpcode>(hdr.opcode);
            const bool is_worker_rpc_rsp =
                op == GpuIpcOpcode::PresentRingInitAck ||
                op == GpuIpcOpcode::BlobCacheGetRsp ||
                op == GpuIpcOpcode::BlobCachePutRsp ||
                op == GpuIpcOpcode::BlobCacheLoadNamedRsp ||
                op == GpuIpcOpcode::BlobCacheSaveNamedRsp;
            if (is_worker_rpc_rsp) {
                std::shared_ptr<PendingRpc> waiter;
                {
                    std::lock_guard lock(rpc_mu_);
                    if (auto it = pending_rpcs_.find(hdr.req_id); it != pending_rpcs_.end()) {
                        waiter = it->second;
                    }
                }
                if (waiter) {
                    std::lock_guard wlock(waiter->mu);
                    waiter->rsp_opcode = hdr.opcode;
                    waiter->rsp_body = std::move(body);
                    waiter->done = true;
                    waiter->cv.notify_all();
                }
                continue;
            }

            {
                std::lock_guard lock(ctrl_mu_);
                ctrl_queue_.push_back(QueuedRequest{hdr, std::move(body)});
            }
            ctrl_cv_.notify_one();
        }

        // Wake all waiting RPC callers and control loop when pipe disconnects.
        stop_flag_.store(true, std::memory_order_release);
        {
            std::lock_guard lock(rpc_mu_);
            for (auto& [_, w] : pending_rpcs_) {
                std::lock_guard wlock(w->mu);
                w->cv.notify_all();
            }
        }
        ctrl_cv_.notify_all();
    }

    void control_loop() noexcept {
        for (;;) {
            QueuedRequest q{};
            {
                std::unique_lock lock(ctrl_mu_);
                ctrl_cv_.wait(lock, [&]() {
                    return !ctrl_queue_.empty() || stop_flag_.load(std::memory_order_acquire);
                });
                if (ctrl_queue_.empty()) {
                    break;
                }
                q = std::move(ctrl_queue_.front());
                ctrl_queue_.pop_front();
            }
            if (!handle_control_request(q.hdr, q.body)) {
                break;
            }
        }
    }

    bool handle_control_request(const GpuIpcHeader& hdr, const std::vector<uint8_t>& body) noexcept {
        const auto op = static_cast<GpuIpcOpcode>(hdr.opcode);
        switch (op) {
            case GpuIpcOpcode::HelloReq:
                handle_hello(hdr.req_id, body);
                return true;
            case GpuIpcOpcode::OpenCtxReq:
                handle_open_ctx(hdr.req_id, body);
                return true;
            case GpuIpcOpcode::CloseCtxReq:
                handle_close_ctx(hdr.req_id, body);
                return true;
            case GpuIpcOpcode::AuthorizeCbReq:
                handle_authorize_cb(hdr.req_id, body);
                return true;
            case GpuIpcOpcode::CopyVideoToCbReq:
                handle_copy_video_to_cb(hdr.req_id, body);
                return true;
            case GpuIpcOpcode::CopyCbToVideoReq:
                handle_copy_cb_to_video(hdr.req_id, body);
                return true;
            case GpuIpcOpcode::EvictVideoHandle:
                handle_evict_video(body);
                return true;
            case GpuIpcOpcode::QueryMemtrackReq:
                handle_query_memtrack(hdr.req_id, body);
                return true;
            case GpuIpcOpcode::QueryTelemetryReq:
                handle_query_telemetry(hdr.req_id);
                return true;
            case GpuIpcOpcode::SandboxSelfTestReq:
                handle_sandbox_self_test(hdr.req_id);
                return true;
            case GpuIpcOpcode::ShutdownReq:
                clean_shutdown_.store(true, std::memory_order_release);
                shutdown_all();
                (void)send_message(GpuIpcOpcode::ShutdownRsp, hdr.req_id, {}, 2000u);
                return false;
            default:
                return true;
        }
    }

    void handle_hello(uint64_t req_id, const std::vector<uint8_t>& body) noexcept {
        HelloRspPayload rsp{};
        rsp.worker_pid = GetCurrentProcessId();
        HelloReqPayload req{};
        if (!decode_gpu_ipc_pod(body, req)) {
            rsp.status = 22u;
            (void)send_message(GpuIpcOpcode::HelloRsp, req_id,
                               std::as_bytes(std::span<const HelloRspPayload, 1>(&rsp, 1)));
            return;
        }
        parent_pid_ = req.parent_pid;

        LUID wanted{req.adapter_luid_low, req.adapter_luid_high};
        LUID actual{};
        d3d_device_ = create_worker_d3d11_device_for_luid(wanted, d3d_context_, actual);
        if (!d3d_device_) {
            rsp.status = 19u; // ENODEV
            (void)send_message(GpuIpcOpcode::HelloRsp, req_id,
                               std::as_bytes(std::span<const HelloRspPayload, 1>(&rsp, 1)));
            return;
        }
        adapter_luid_ = actual;
        rsp.adapter_luid_low = actual.LowPart;
        rsp.adapter_luid_high = actual.HighPart;

        local_presenter_.set_publish_callback([this](const qiv::gfx::PublishedFrame& f) {
            on_frame_published(f);
        });
        brokered_cache_ = std::make_shared<IpcBrokeredBlobCache>(*this);

        const qiv::gfx::AngleSubBackend requested_angle_sub =
            (req.angle_sub_backend == static_cast<uint32_t>(qiv::gfx::AngleSubBackend::D3D11))
                ? qiv::gfx::AngleSubBackend::D3D11
                : ((req.angle_sub_backend == static_cast<uint32_t>(qiv::gfx::AngleSubBackend::Vulkan))
                       ? qiv::gfx::AngleSubBackend::Vulkan
                       : qiv::gfx::AngleSubBackend::Auto);
        auto angle_res = qiv::gfx::AngleBackend::create(
            d3d_device_.Get(), &local_presenter_, {}, {}, req.shader_cache_max_bytes, {},
            brokered_cache_, requested_angle_sub);
        if (!angle_res.has_value() && requested_angle_sub == qiv::gfx::AngleSubBackend::Vulkan) {
            angle_res = qiv::gfx::AngleBackend::create(
                d3d_device_.Get(), &local_presenter_, {}, {}, req.shader_cache_max_bytes, {},
                brokered_cache_, qiv::gfx::AngleSubBackend::D3D11);
        }
        if (!angle_res.has_value()) {
            rsp.status = 5u; // EIO
            const size_t n = std::min(angle_res.error().size(), sizeof(rsp.renderer_name) - 1u);
            std::memcpy(rsp.renderer_name, angle_res.error().data(), n);
            (void)send_message(GpuIpcOpcode::HelloRsp, req_id,
                               std::as_bytes(std::span<const HelloRspPayload, 1>(&rsp, 1)));
            return;
        }
        angle_backend_ = std::move(*angle_res);
        if ((req.flags & kHelloFlagPostCrashFallback) != 0u) {
            angle_backend_->set_allow_post_fallback_es3_downgrade(true);
        }

        if (req.enable_vulkan != 0u) {
            auto vk_res = qiv::gfx::VulkanBackend::create(
                d3d_device_.Get(), actual, &local_presenter_, nullptr, {}, req.shader_cache_max_bytes, brokered_cache_);
            if (vk_res.has_value()) {
                vulkan_backend_ = std::move(*vk_res);
                vulkan_backend_->set_sync_irq_callback([this](uint64_t sync_id) {
                    SyncIrqPayload pkt{sync_id};
                    (void)send_message(
                        GpuIpcOpcode::SyncIrq, 0ULL,
                        std::as_bytes(std::span<const SyncIrqPayload, 1>(&pkt, 1)), 1000u);
                });
            }
        }

        session_factory_ = vulkan_backend_
                               ? vulkan_backend_->create_session_factory(angle_backend_.get())
                               : angle_backend_->create_session_factory();

        rsp.status = 0u;
        rsp.vulkan_active = vulkan_backend_ ? 1u : 0u;
        rsp.guest_vk_api_version = vulkan_backend_ ? vulkan_backend_->api_version() : 0u;
        rsp.guest_gles_version = angle_backend_->backed_gles_version();
        rsp.angle_vulkan_active = angle_backend_->is_vulkan_backend() ? 1u : 0u;
        rsp.parallel_shader_compile_active = angle_backend_->parallel_shader_compile_active() ? 1u : 0u;
        rsp.reserved0 = 0u;
        const std::string label =
            vulkan_backend_ ? vulkan_backend_->renderer_label() : angle_backend_->gl_renderer_string();
        const size_t n = std::min(label.size(), sizeof(rsp.renderer_name) - 1u);
        std::memcpy(rsp.renderer_name, label.data(), n);
        (void)send_message(GpuIpcOpcode::HelloRsp, req_id,
                           std::as_bytes(std::span<const HelloRspPayload, 1>(&rsp, 1)));
    }

    void handle_open_ctx(uint64_t req_id, const std::vector<uint8_t>& body) noexcept {
        OpenCtxRspPayload rsp{};
        OpenCtxReqPayload req{};
        if (!decode_gpu_ipc_pod(body, req)) {
            rsp.status_errno = 22u;
            (void)send_message(GpuIpcOpcode::OpenCtxRsp, req_id,
                               std::as_bytes(std::span<const OpenCtxRspPayload, 1>(&rsp, 1)));
            return;
        }
        rsp.ctx_id = req.ctx_id;

        struct ScopedOwnedHandles {
            HANDLE sec = nullptr;
            HANDLE evt = nullptr;
            ~ScopedOwnedHandles() {
                if (sec != nullptr) { CloseHandle(sec); }
                if (evt != nullptr) { CloseHandle(evt); }
            }
        } owned{
            reinterpret_cast<HANDLE>(static_cast<uintptr_t>(req.remote_section_handle)),
            reinterpret_cast<HANDLE>(static_cast<uintptr_t>(req.remote_wake_event)),
        };

        if (req.ctx_id >= QIV_ASG_MAX_CONTEXTS || !session_factory_ ||
            owned.sec == nullptr || owned.evt == nullptr) {
            rsp.status_errno = 22u;
            (void)send_message(GpuIpcOpcode::OpenCtxRsp, req_id,
                               std::as_bytes(std::span<const OpenCtxRspPayload, 1>(&rsp, 1)));
            return;
        }

        void* view = MapViewOfFile(owned.sec, FILE_MAP_READ | FILE_MAP_WRITE, 0u, 0u, static_cast<SIZE_T>(QIV_ASG_SLOT_SIZE));
        if (view == nullptr) {
            rsp.status_errno = 12u;
            (void)send_message(GpuIpcOpcode::OpenCtxRsp, req_id,
                               std::as_bytes(std::span<const OpenCtxRspPayload, 1>(&rsp, 1)));
            return;
        }

        auto* slot_ptr = static_cast<uint8_t*>(view);
        constexpr size_t kToTotal = sizeof(QivRingHeader) + QIV_ASG_TO_HOST_RING_CAPACITY;
        constexpr size_t kFromTotal = sizeof(QivRingHeader) + QIV_ASG_FROM_HOST_RING_CAPACITY;
        auto to_host = qiv::abi::SpscRingView::attach(slot_ptr + QIV_ASG_TO_HOST_OFFSET, kToTotal);
        auto from_host = qiv::abi::SpscRingView::attach(slot_ptr + QIV_ASG_FROM_HOST_OFFSET, kFromTotal);
        if (!to_host.has_value() || !from_host.has_value()) {
            UnmapViewOfFile(view);
            rsp.status_errno = 22u;
            (void)send_message(GpuIpcOpcode::OpenCtxRsp, req_id,
                               std::as_bytes(std::span<const OpenCtxRspPayload, 1>(&rsp, 1)));
            return;
        }

        auto handler = session_factory_(req.ctx_id);
        if (!handler) {
            UnmapViewOfFile(view);
            rsp.status_errno = 22u;
            (void)send_message(GpuIpcOpcode::OpenCtxRsp, req_id,
                               std::as_bytes(std::span<const OpenCtxRspPayload, 1>(&rsp, 1)));
            return;
        }

        HANDLE sec = owned.sec;
        HANDLE evt = owned.evt;
        owned.sec = nullptr;
        owned.evt = nullptr;

        auto ctx = std::make_unique<WorkerContext>();
        ctx->ctx_id = req.ctx_id;
        ctx->section_handle = sec;
        ctx->wake_event = evt;
        ctx->mapped_view = view;
        ctx->handler = std::move(handler);
        auto* hdr = reinterpret_cast<QivAsgContextHeader*>(slot_ptr + QIV_ASG_CTX_HEADER_OFFSET);
        const qiv::devices::GuestPrincipal principal{.uid = req.uid, .tgid = req.tgid};
        ctx->channel = std::make_unique<qiv::devices::AsgContextChannel>(
            req.ctx_id,
            hdr,
            *to_host,
            *from_host,
            evt,
            &ctx->stop_flag,
            [this](uint32_t id) {
                CtxIdPayload pkt{id, 0u};
                (void)send_message(
                    GpuIpcOpcode::CtxIrq, 0ULL,
                    std::as_bytes(std::span<const CtxIdPayload, 1>(&pkt, 1)), 1000u);
            },
            req.tgid,
            principal);

        WorkerContext* const raw_ctx = ctx.get();
        ctx->thread = std::thread([raw_ctx]() {
            raw_ctx->handler->run(*raw_ctx->channel);
        });

        std::unique_ptr<WorkerContext> collided;
        {
            std::lock_guard lock(ctxs_mu_);
            if (ctxs_[req.ctx_id]) {
                // Move collided entry out so thread join happens outside ctxs_mu_.
                collided = std::move(ctxs_[req.ctx_id]);
            }
            ctxs_[req.ctx_id] = std::move(ctx);
        }
        if (collided) {
            close_context_entry(std::move(collided));
        } else {
            active_ctxs_.fetch_add(1u, std::memory_order_release);
        }

        rsp.status_errno = 0u;
        (void)send_message(GpuIpcOpcode::OpenCtxRsp, req_id,
                           std::as_bytes(std::span<const OpenCtxRspPayload, 1>(&rsp, 1)));
    }

    static void close_context_entry(std::unique_ptr<WorkerContext> ctx) noexcept {
        if (!ctx) {
            return;
        }
        ctx->stop_flag.store(true, std::memory_order_release);
        if (ctx->wake_event != nullptr) {
            SetEvent(ctx->wake_event);
        }
        if (ctx->thread.joinable()) {
            ctx->thread.join();
        }
        ctx->handler.reset();
        ctx->channel.reset();
        if (ctx->mapped_view != nullptr) {
            UnmapViewOfFile(ctx->mapped_view);
            ctx->mapped_view = nullptr;
        }
        if (ctx->section_handle != nullptr) {
            CloseHandle(ctx->section_handle);
            ctx->section_handle = nullptr;
        }
        if (ctx->wake_event != nullptr) {
            CloseHandle(ctx->wake_event);
            ctx->wake_event = nullptr;
        }
    }

    void handle_close_ctx(uint64_t req_id, const std::vector<uint8_t>& body) noexcept {
        CtxIdPayload req{};
        if (decode_gpu_ipc_pod(body, req) && req.ctx_id < QIV_ASG_MAX_CONTEXTS) {
            std::unique_ptr<WorkerContext> target;
            {
                std::lock_guard lock(ctxs_mu_);
                target = std::move(ctxs_[req.ctx_id]);
            }
            if (target) {
                close_context_entry(std::move(target));
                active_ctxs_.fetch_sub(1u, std::memory_order_release);
            }
        }
        (void)send_message(GpuIpcOpcode::CloseCtxRsp, req_id,
                           std::as_bytes(std::span<const CtxIdPayload, 1>(&req, 1)));
    }

    void handle_authorize_cb(uint64_t req_id, const std::vector<uint8_t>& body) noexcept {
        VideoCopyRspPayload rsp{};
        rsp.auth_result = static_cast<int32_t>(qiv::gfx::ColorBufferAuthResult::NotFound);
        AuthorizeCbReqPayload req{};
        if (angle_backend_ && decode_gpu_ipc_pod(body, req)) {
            qiv::gfx::ColorBufferToken tok{};
            std::memcpy(tok.bytes.data(), req.token, sizeof(req.token));
            rsp.auth_result = static_cast<int32_t>(
                angle_backend_->authorize_color_buffer(req.color_buffer_id, tok));
        }
        (void)send_message(GpuIpcOpcode::VideoCopyRsp, req_id,
                           std::as_bytes(std::span<const VideoCopyRspPayload, 1>(&rsp, 1)));
    }

    void handle_copy_video_to_cb(uint64_t req_id, const std::vector<uint8_t>& body) noexcept {
        VideoCopyRspPayload rsp{};
        rsp.auth_result = static_cast<int32_t>(qiv::gfx::ColorBufferAuthResult::NotFound);
        VideoCopyReqPayload req{};
        if (angle_backend_ && decode_gpu_ipc_pod(body, req)) {
            qiv::gfx::ColorBufferToken tok{};
            std::memcpy(tok.bytes.data(), req.token, sizeof(req.token));
            HANDLE h = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(req.remote_shared_handle));
            rsp.auth_result = static_cast<int32_t>(
                angle_backend_->copy_video_shared_to_color_buffer(
                    req.color_buffer_id, tok, h, req.width, req.height));
        }
        (void)send_message(GpuIpcOpcode::VideoCopyRsp, req_id,
                           std::as_bytes(std::span<const VideoCopyRspPayload, 1>(&rsp, 1)));
    }

    void handle_copy_cb_to_video(uint64_t req_id, const std::vector<uint8_t>& body) noexcept {
        VideoCopyRspPayload rsp{};
        rsp.auth_result = static_cast<int32_t>(qiv::gfx::ColorBufferAuthResult::NotFound);
        VideoCopyReqPayload req{};
        if (angle_backend_ && decode_gpu_ipc_pod(body, req)) {
            qiv::gfx::ColorBufferToken tok{};
            std::memcpy(tok.bytes.data(), req.token, sizeof(req.token));
            HANDLE h = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(req.remote_shared_handle));
            rsp.auth_result = static_cast<int32_t>(
                angle_backend_->copy_color_buffer_to_video_shared(
                    req.color_buffer_id, tok, h, rsp.width, rsp.height));
        }
        (void)send_message(GpuIpcOpcode::VideoCopyRsp, req_id,
                           std::as_bytes(std::span<const VideoCopyRspPayload, 1>(&rsp, 1)));
    }

    void handle_evict_video(const std::vector<uint8_t>& body) noexcept {
        EvictVideoHandlePayload req{};
        if (decode_gpu_ipc_pod(body, req)) {
            HANDLE h = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(req.remote_shared_handle));
            if (angle_backend_ && h != nullptr) {
                angle_backend_->evict_video_shared_handle(h);
            }
            if (h != nullptr && h != INVALID_HANDLE_VALUE) {
                CloseHandle(h);
            }
        }
    }

    void handle_query_memtrack(uint64_t req_id, const std::vector<uint8_t>& body) noexcept {
        QueryMemtrackRspPayload rsp{};
        QueryMemtrackReqPayload req{};
        if (decode_gpu_ipc_pod(body, req)) {
            rsp.ok = 1u;
            rsp.gl_bytes = angle_backend_ ? angle_backend_->uid_color_buffer_bytes(req.uid) : 0ULL;
            rsp.gfx_bytes = vulkan_backend_ ? vulkan_backend_->uid_vram_bytes(req.uid) : 0ULL;
        }
        (void)send_message(GpuIpcOpcode::QueryMemtrackRsp, req_id,
                           std::as_bytes(std::span<const QueryMemtrackRspPayload, 1>(&rsp, 1)));
    }

    void handle_query_telemetry(uint64_t req_id) noexcept {
        TelemetryRspPayload tel{};
        if (angle_backend_) {
            tel.cpu_readbacks += angle_backend_->cpu_readback_count();
            tel.sw_lock_readbacks += angle_backend_->sw_lock_readback_count();
            tel.transcoded_textures += angle_backend_->transcoded_texture_count();
            tel.transcoded_vram_saved += angle_backend_->transcoded_vram_saved_bytes();
            tel.shader_cache_hits += angle_backend_->shader_cache_hits();
            tel.shader_cache_puts += angle_backend_->shader_cache_puts();
            tel.shader_cache_bytes += angle_backend_->shader_cache_bytes();
        }
        if (vulkan_backend_) {
            tel.cpu_readbacks += vulkan_backend_->cpu_readback_count();
            tel.transcoded_textures += vulkan_backend_->transcoded_texture_count();
            tel.transcoded_vram_saved += vulkan_backend_->transcoded_vram_saved_bytes();
            tel.vk_submissions = vulkan_backend_->vk_submissions_count();
            tel.async_pipeline_compiles = vulkan_backend_->async_pipeline_compiles_count();
            tel.vk_active_sessions = vulkan_backend_->vk_active_sessions_count();
            tel.vk_live_handles = vulkan_backend_->live_vk_handle_count();
            tel.vk_active_uid_devices = vulkan_backend_->active_app_uid_device_count();
            tel.vk_pipeline_cache_loaded = vulkan_backend_->pipeline_cache_loaded() ? 1u : 0u;
        }
        tel.active_contexts = active_ctxs_.load(std::memory_order_acquire);
        (void)send_message(GpuIpcOpcode::QueryTelemetryRsp, req_id,
                           std::as_bytes(std::span<const TelemetryRspPayload, 1>(&tel, 1)));
    }

    void handle_sandbox_self_test(uint64_t req_id) noexcept {
        const auto rsp = run_sandbox_self_test(parent_pid_, angle_backend_ != nullptr);
        (void)send_message(GpuIpcOpcode::SandboxSelfTestRsp, req_id,
                           std::as_bytes(std::span<const SandboxSelfTestRspPayload, 1>(&rsp, 1)));
    }

    void shutdown_all() noexcept {
        if (shut_down_.exchange(true, std::memory_order_acq_rel)) {
            return;
        }
        local_presenter_.set_publish_callback({});
        std::array<std::unique_ptr<WorkerContext>, QIV_ASG_MAX_CONTEXTS> to_close{};
        {
            std::lock_guard lock(ctxs_mu_);
            for (size_t i = 0; i < QIV_ASG_MAX_CONTEXTS; ++i) {
                if (ctxs_[i]) {
                    ctxs_[i]->stop_flag.store(true, std::memory_order_release);
                    if (ctxs_[i]->wake_event != nullptr) {
                        SetEvent(ctxs_[i]->wake_event);
                    }
                    to_close[i] = std::move(ctxs_[i]);
                }
            }
        }
        for (auto& c : to_close) {
            close_context_entry(std::move(c));
        }
        active_ctxs_.store(0u, std::memory_order_release);

        if (vulkan_backend_) {
            vulkan_backend_->set_sync_irq_callback({});
            vulkan_backend_->shutdown();
            vulkan_backend_.reset();
        }
        angle_backend_.reset();
        {
            std::lock_guard lock(present_mu_);
            release_present_ring_locked();
        }
        d3d_context_.Reset();
        d3d_device_.Reset();
        brokered_cache_.reset();
    }

    GpuIpcPipe pipe_;
    HANDLE stop_event_ = nullptr;
    std::atomic<bool> stop_flag_{false};
    std::atomic<bool> shut_down_{false};
    std::atomic<bool> clean_shutdown_{false};
    std::atomic<uint64_t> next_worker_req_id_{1ULL << 48};
    uint32_t parent_pid_ = 0u;
    LUID adapter_luid_{};

    std::mutex send_mu_;
    std::mutex rpc_mu_;
    std::unordered_map<uint64_t, std::shared_ptr<PendingRpc>> pending_rpcs_;

    std::mutex ctrl_mu_;
    std::condition_variable ctrl_cv_;
    std::deque<QueuedRequest> ctrl_queue_;
    std::thread reader_thread_;

    Microsoft::WRL::ComPtr<ID3D11Device> d3d_device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> d3d_context_;
    qiv::gfx::FramePresenter local_presenter_;
    std::shared_ptr<qiv::gfx::IBlobCacheStore> brokered_cache_;
    std::unique_ptr<qiv::gfx::AngleBackend> angle_backend_;
    std::unique_ptr<qiv::gfx::VulkanBackend> vulkan_backend_;
    qiv::devices::RenderSessionFactory session_factory_;

    std::mutex present_mu_;
    std::array<PresentRingSlot, 3> present_ring_{};
    uint32_t present_gen_ = 0u;
    uint32_t present_width_ = 0u;
    uint32_t present_height_ = 0u;
    uint32_t present_next_slot_ = 0u;

    std::mutex ctxs_mu_;
    std::array<std::unique_ptr<WorkerContext>, QIV_ASG_MAX_CONTEXTS> ctxs_{};
    std::atomic<uint32_t> active_ctxs_{0u};
};

} // namespace

int run_gpu_worker_process(const std::wstring& pipe_name) noexcept {
    HANDLE stop_evt = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (stop_evt == nullptr) {
        return 2;
    }
    auto pipe_res = connect_private_gpu_pipe(pipe_name, stop_evt, 10000u);
    CloseHandle(stop_evt);
    if (!pipe_res.has_value()) {
        std::fprintf(stderr, "[QivGpuWorker] pipe connect failed: %s\n", pipe_res.error().c_str());
        return 3;
    }
    WorkerSessionHost host(std::move(*pipe_res));
    return host.run();
}

} // namespace qiv::gpu_worker

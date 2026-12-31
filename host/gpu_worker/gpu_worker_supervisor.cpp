// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "gpu_worker/gpu_worker_supervisor.hpp"

#include <bcrypt.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>

namespace qiv::gpu_worker {

namespace {

uint64_t steady_now_ms() noexcept {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

uint64_t random_pipe_nonce(uint64_t fallback_counter) noexcept {
    uint64_t nonce = 0ULL;
    if (BCryptGenRandom(
            nullptr,
            reinterpret_cast<PUCHAR>(&nonce),
            static_cast<ULONG>(sizeof(nonce)),
            BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0 &&
        nonce != 0ULL) {
        return nonce;
    }
    return (static_cast<uint64_t>(GetTickCount64()) << 20) ^
           (static_cast<uint64_t>(GetCurrentProcessId()) << 8) ^
           fallback_counter;
}

} // namespace

RestartAction RestartCircuitBreaker::on_crash(uint64_t now_ms, bool vulkan_active) noexcept {
    while (!recent_crash_ms_.empty() &&
           now_ms >= recent_crash_ms_.front() &&
           (now_ms - recent_crash_ms_.front()) > kWindowMs) {
        recent_crash_ms_.pop_front();
    }
    recent_crash_ms_.push_back(now_ms);
    if (recent_crash_ms_.size() <= kMaxRestartsInWindow) {
        return RestartAction::Restart;
    }
    if (vulkan_active && !fell_back_to_angle_) {
        fell_back_to_angle_ = true;
        return RestartAction::FallbackAngleOnly;
    }
    return RestartAction::HaltWithBanner;
}

void RestartCircuitBreaker::reset() noexcept {
    recent_crash_ms_.clear();
    fell_back_to_angle_ = false;
}

GpuWorkerSupervisor::GpuWorkerSupervisor(const GpuWorkerConfig& cfg)
    : cfg_(cfg),
      frame_receiver_(cfg.ui_d3d_device),
      active_luid_(cfg.adapter_luid) {
    if (!cfg_.shader_cache_dir.empty()) {
        disk_cache_ = std::make_shared<qiv::gfx::ShaderDiskCache>(
            cfg_.shader_cache_dir, cfg_.shader_cache_max_bytes);
    }
}

GpuWorkerSupervisor::~GpuWorkerSupervisor() {
    shutdown();
}

std::expected<std::unique_ptr<GpuWorkerSupervisor>, std::string> GpuWorkerSupervisor::create(
    const GpuWorkerConfig& cfg) {
    if (cfg.ui_d3d_device == nullptr || cfg.presenter == nullptr) {
        return std::unexpected("GpuWorkerSupervisor::create: null ui_d3d_device or presenter");
    }

    auto sup = std::unique_ptr<GpuWorkerSupervisor>(new GpuWorkerSupervisor(cfg));
    sup->stop_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    sup->worker_changed_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    sup->pipe_cancel_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (sup->stop_event_ == nullptr ||
        sup->worker_changed_event_ == nullptr ||
        sup->pipe_cancel_event_ == nullptr) {
        return std::unexpected("GpuWorkerSupervisor::create: CreateEventW failed");
    }

    auto init_res = sup->spawn_and_handshake(cfg.enable_vulkan, cfg.angle_sub_backend);
    if (!init_res.has_value()) {
        sup->shutdown();
        return std::unexpected(init_res.error());
    }

    sup->watch_thread_ = std::thread([raw = sup.get()]() { raw->watch_loop(); });
    sup->telemetry_thread_ = std::thread([raw = sup.get()]() { raw->telemetry_loop(); });
    return sup;
}

void GpuWorkerSupervisor::attach_asg_device(qiv::devices::QivAsgDevice* asg) noexcept {
    asg_device_.store(asg, std::memory_order_release);
}

void GpuWorkerSupervisor::shutdown() noexcept {
    if (shutting_down_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    asg_device_.store(nullptr, std::memory_order_release);
    {
        std::lock_guard tlock(telemetry_mu_);
        telemetry_refresh_requested_ = false;
    }
    telemetry_cv_.notify_all();
    if (stop_event_ != nullptr) {
        SetEvent(stop_event_);
    }
    if (worker_changed_event_ != nullptr) {
        SetEvent(worker_changed_event_);
    }
    if (watch_thread_.joinable()) {
        watch_thread_.join();
    }
    stop_active_worker_session(/*send_shutdown_rpc=*/true);
    if (telemetry_thread_.joinable()) {
        telemetry_thread_.join();
    }
    frame_receiver_.reset();
    {
        std::lock_guard lock(video_mu_);
        video_remote_handles_.clear();
    }
    if (pipe_cancel_event_ != nullptr) {
        CloseHandle(pipe_cancel_event_);
        pipe_cancel_event_ = nullptr;
    }
    if (worker_changed_event_ != nullptr) {
        CloseHandle(worker_changed_event_);
        worker_changed_event_ = nullptr;
    }
    if (stop_event_ != nullptr) {
        CloseHandle(stop_event_);
        stop_event_ = nullptr;
    }
}

std::string GpuWorkerSupervisor::renderer_label() const {
    std::lock_guard lock(state_mu_);
    return renderer_label_;
}

std::string GpuWorkerSupervisor::banner_message() const {
    std::lock_guard lock(state_mu_);
    return banner_message_;
}

void GpuWorkerSupervisor::abort_all_pending_rpcs() noexcept {
    std::lock_guard lock(rpc_mu_);
    for (auto& [_, w] : pending_rpcs_) {
        std::lock_guard wlock(w->mu);
        w->aborted = true;
        w->cv.notify_all();
    }
}

void GpuWorkerSupervisor::stop_active_worker_session(bool send_shutdown_rpc) noexcept {
    if (send_shutdown_rpc && pipe_.valid() && worker_.valid()) {
        std::vector<uint8_t> ignored;
        (void)send_rpc_and_wait(
            GpuIpcOpcode::ShutdownReq, {}, GpuIpcOpcode::ShutdownRsp, ignored, 4000u);
    }

    if (pipe_cancel_event_ != nullptr) {
        SetEvent(pipe_cancel_event_);
    }
    abort_all_pending_rpcs();
    // Always join reader_thread_ BEFORE closing pipe_ so no thread holds a live
    // overlapped ReadFile/CancelIoEx on the handle while it is closed.
    if (reader_thread_.joinable()) {
        reader_thread_.join();
    }
    {
        std::lock_guard slock(send_mu_);
        pipe_.close();
    }

    SandboxedWorkerProcess old_worker;
    {
        std::lock_guard lock(session_mu_);
        old_worker = std::move(worker_);
        worker_pid_.store(0u, std::memory_order_release);
        worker_integrity_rid_.store(0u, std::memory_order_release);
    }
    old_worker.close(send_shutdown_rpc ? 3000u : 0u);
    {
        std::lock_guard vlock(video_mu_);
        video_remote_handles_.clear();
    }
}

std::expected<void, std::string> GpuWorkerSupervisor::spawn_and_handshake(
    bool enable_vulkan,
    qiv::gfx::AngleSubBackend angle_sub_backend,
    bool post_crash_fallback) {
    ResetEvent(pipe_cancel_event_);

    const uint64_t nonce = random_pipe_nonce(nonce_counter_.fetch_add(1ULL, std::memory_order_relaxed));
    auto pipe_res = create_private_gpu_pipe(GetCurrentProcessId(), nonce, nullptr);
    if (!pipe_res.has_value()) {
        return std::unexpected(pipe_res.error());
    }
    GpuIpcPipe new_pipe = std::move(*pipe_res);

    SandboxLaunchOptions lopts{};
    lopts.worker_exe_path = cfg_.worker_exe_path;
    lopts.pipe_name = new_pipe.pipe_name();
    lopts.enable_sandbox = cfg_.enable_sandbox;
    auto proc_res = launch_sandboxed_gpu_worker(lopts);
    if (!proc_res.has_value()) {
        return std::unexpected(proc_res.error());
    }
    SandboxedWorkerProcess new_proc = std::move(*proc_res);

    // Wait for worker pipe connect, aborting immediately if the child process exits early.
    bool accepted = false;
    DWORD early_exit_code = STILL_ACTIVE;
    const auto accept_dl = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (std::chrono::steady_clock::now() < accept_dl) {
        if (new_pipe.accept_client(stop_event_, 100u)) {
            accepted = true;
            break;
        }
        if (WaitForSingleObject(stop_event_, 0u) == WAIT_OBJECT_0) {
            break;
        }
        if (WaitForSingleObject(new_proc.process_handle(), 0u) == WAIT_OBJECT_0) {
            (void)GetExitCodeProcess(new_proc.process_handle(), &early_exit_code);
            break;
        }
    }
    if (!accepted) {
        if (early_exit_code == STILL_ACTIVE) {
            (void)GetExitCodeProcess(new_proc.process_handle(), &early_exit_code);
        }
        new_proc.close(0u);
        char ebuf[192]{};
        std::snprintf(
            ebuf, sizeof(ebuf),
            "qiv_gpu_worker.exe failed to connect to IPC pipe (exit_code=0x%08lX)",
            static_cast<unsigned long>(early_exit_code));
        return std::unexpected(std::string(ebuf));
    }

    worker_gen_.fetch_add(1ULL, std::memory_order_acq_rel);
    {
        std::lock_guard lock(session_mu_);
        worker_ = std::move(new_proc);
        pipe_ = std::move(new_pipe);
        worker_pid_.store(worker_.pid(), std::memory_order_release);
        worker_integrity_rid_.store(worker_.integrity_rid(), std::memory_order_release);
    }

    reader_thread_ = std::thread([this]() { reader_loop(); });

    HelloReqPayload hreq{};
    hreq.adapter_luid_low = cfg_.adapter_luid.LowPart;
    hreq.adapter_luid_high = cfg_.adapter_luid.HighPart;
    hreq.enable_vulkan = enable_vulkan ? 1u : 0u;
    hreq.parent_pid = GetCurrentProcessId();
    hreq.shader_cache_max_bytes = cfg_.shader_cache_max_bytes;
    hreq.angle_sub_backend = static_cast<uint32_t>(angle_sub_backend);
    hreq.flags = post_crash_fallback ? kHelloFlagPostCrashFallback : 0u;

    std::vector<uint8_t> hrsp_body;
    if (!send_rpc_and_wait(
            GpuIpcOpcode::HelloReq,
            std::as_bytes(std::span<const HelloReqPayload, 1>(&hreq, 1)),
            GpuIpcOpcode::HelloRsp,
            hrsp_body,
            15000u)) {
        stop_active_worker_session(false);
        return std::unexpected("qiv_gpu_worker.exe Hello handshake failed or timed out");
    }

    HelloRspPayload hrsp{};
    if (!decode_gpu_ipc_pod(hrsp_body, hrsp) || hrsp.status != 0u) {
        std::string msg = "qiv_gpu_worker.exe initialization failed";
        if (hrsp.renderer_name[0] != '\0') {
            hrsp.renderer_name[sizeof(hrsp.renderer_name) - 1u] = '\0';
            msg += ": ";
            msg += hrsp.renderer_name;
        }
        stop_active_worker_session(false);
        return std::unexpected(std::move(msg));
    }

    hrsp.renderer_name[sizeof(hrsp.renderer_name) - 1u] = '\0';
    vulkan_active_.store(hrsp.vulkan_active != 0u, std::memory_order_release);
    guest_vk_api_version_.store(hrsp.guest_vk_api_version, std::memory_order_release);
    const uint32_t safe_gles_ver =
        (hrsp.guest_gles_version == 0x30002u || hrsp.guest_gles_version == 0x30001u)
            ? hrsp.guest_gles_version
            : 0x30000u;
    guest_gles_version_.store(safe_gles_ver, std::memory_order_release);
    angle_vulkan_active_.store(hrsp.angle_vulkan_active != 0u, std::memory_order_release);
    parallel_shader_compile_active_.store(
        hrsp.parallel_shader_compile_active != 0u, std::memory_order_release);
    {
        std::lock_guard lock(state_mu_);
        active_luid_.LowPart = hrsp.adapter_luid_low;
        active_luid_.HighPart = hrsp.adapter_luid_high;
        renderer_label_ = hrsp.renderer_name;
    }
    return {};
}

bool GpuWorkerSupervisor::send_message_locked_pipe(
    GpuIpcOpcode opcode,
    uint64_t req_id,
    std::span<const std::byte> body,
    uint32_t timeout_ms) const noexcept {
    std::lock_guard lock(send_mu_);
    if (!pipe_.valid()) {
        return false;
    }
    return pipe_.write_message(opcode, req_id, body, pipe_cancel_event_, timeout_ms);
}

bool GpuWorkerSupervisor::send_rpc_and_wait(
    GpuIpcOpcode req_op,
    std::span<const std::byte> body,
    GpuIpcOpcode expected_rsp_op,
    std::vector<uint8_t>& out_rsp_body,
    uint32_t timeout_ms,
    bool* out_sent) const noexcept {
    if (out_sent != nullptr) {
        *out_sent = false;
    }
    if (halted_.load(std::memory_order_acquire) ||
        (req_op != GpuIpcOpcode::ShutdownReq && shutting_down_.load(std::memory_order_acquire))) {
        return false;
    }
    const uint64_t req_id = next_req_id_.fetch_add(1ULL, std::memory_order_relaxed);
    auto waiter = std::make_shared<PendingRpc>();
    {
        std::lock_guard lock(rpc_mu_);
        pending_rpcs_[req_id] = waiter;
    }

    if (!send_message_locked_pipe(req_op, req_id, body, timeout_ms)) {
        std::lock_guard lock(rpc_mu_);
        pending_rpcs_.erase(req_id);
        return false;
    }
    if (out_sent != nullptr) {
        *out_sent = true;
    }

    std::unique_lock lock(waiter->mu);
    const bool got = waiter->cv.wait_for(
        lock,
        std::chrono::milliseconds(timeout_ms),
        [&]() { return waiter->done || waiter->aborted; });
    {
        std::lock_guard rlock(rpc_mu_);
        pending_rpcs_.erase(req_id);
    }
    if (!got || !waiter->done || waiter->aborted ||
        waiter->rsp_opcode != static_cast<uint32_t>(expected_rsp_op)) {
        return false;
    }
    out_rsp_body = std::move(waiter->rsp_body);
    return true;
}

void GpuWorkerSupervisor::reader_loop() noexcept {
    while (!shutting_down_.load(std::memory_order_acquire)) {
        GpuIpcHeader hdr{};
        std::vector<uint8_t> body;
        if (!pipe_.read_message(hdr, body, pipe_cancel_event_, INFINITE)) {
            break;
        }

        const auto op = static_cast<GpuIpcOpcode>(hdr.opcode);
        const bool is_host_rpc_rsp =
            op == GpuIpcOpcode::HelloRsp ||
            op == GpuIpcOpcode::OpenCtxRsp ||
            op == GpuIpcOpcode::CloseCtxRsp ||
            op == GpuIpcOpcode::VideoCopyRsp ||
            op == GpuIpcOpcode::QueryMemtrackRsp ||
            op == GpuIpcOpcode::QueryTelemetryRsp ||
            op == GpuIpcOpcode::SandboxSelfTestRsp ||
            op == GpuIpcOpcode::ShutdownRsp;
        if (is_host_rpc_rsp) {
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

        switch (op) {
            case GpuIpcOpcode::CtxIrq: {
                CtxIdPayload pkt{};
                if (decode_gpu_ipc_pod(body, pkt)) {
                    if (auto* asg = asg_device_.load(std::memory_order_acquire); asg != nullptr) {
                        asg->notify_guest_context_from_external(pkt.ctx_id);
                    }
                }
                break;
            }
            case GpuIpcOpcode::SyncIrq: {
                SyncIrqPayload pkt{};
                if (decode_gpu_ipc_pod(body, pkt)) {
                    if (auto* asg = asg_device_.load(std::memory_order_acquire); asg != nullptr) {
                        asg->signal_sync_irq(pkt.sync_id);
                    }
                }
                break;
            }
            case GpuIpcOpcode::PresentRingInit: {
                PresentRingInitPayload init{};
                PresentRingInitAckPayload ack{};
                ack.status = 22u;
                if (decode_gpu_ipc_pod(body, init)) {
                    ack.surface_gen = init.surface_gen;
                    std::array<HANDLE, 3> local_h{};
                    bool dup_ok = false;
                    {
                        std::lock_guard lock(session_mu_);
                        if (worker_.valid()) {
                            dup_ok = true;
                            for (size_t i = 0; i < 3u; ++i) {
                                HANDLE src = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(init.worker_nt_handles[i]));
                                if (src == nullptr ||
                                    DuplicateHandle(
                                        worker_.process_handle(), src,
                                        GetCurrentProcess(), &local_h[i],
                                        DXGI_SHARED_RESOURCE_READ, FALSE, 0u) == FALSE) {
                                    dup_ok = false;
                                    break;
                                }
                            }
                        }
                    }
                    if (dup_ok && frame_receiver_.adopt_present_ring(init.surface_gen, init.width, init.height, local_h)) {
                        ack.status = 0u;
                    } else {
                        for (HANDLE h : local_h) {
                            if (h != nullptr) { CloseHandle(h); }
                        }
                    }
                }
                (void)send_message_locked_pipe(
                    GpuIpcOpcode::PresentRingInitAck,
                    hdr.req_id,
                    std::as_bytes(std::span<const PresentRingInitAckPayload, 1>(&ack, 1)),
                    2000u);
                break;
            }
            case GpuIpcOpcode::FrameReady: {
                FrameReadyPayload fr{};
                if (decode_gpu_ipc_pod(body, fr) && cfg_.presenter != nullptr) {
                    (void)frame_receiver_.on_frame_ready(
                        fr.surface_gen,
                        fr.slot_idx,
                        fr.frame_seq,
                        fr.width,
                        fr.height,
                        fr.y_inverted != 0u,
                        *cfg_.presenter);
                }
                break;
            }
            case GpuIpcOpcode::BlobCacheGetReq: {
                std::span<const uint8_t> key;
                std::span<const uint8_t> unused_val;
                std::vector<uint8_t> rsp(4u, 0u);
                if (disk_cache_ && decode_blob_kv_payload(body, key, unused_val)) {
                    const auto val = disk_cache_->get_copy(key);
                    if (!val.empty() && val.size() <= kMaxBlobValueBytes) {
                        rsp.resize(4u + val.size());
                        const uint32_t out_sz = static_cast<uint32_t>(val.size());
                        std::memcpy(rsp.data(), &out_sz, 4u);
                        std::memcpy(rsp.data() + 4u, val.data(), val.size());
                    }
                }
                (void)send_message_locked_pipe(
                    GpuIpcOpcode::BlobCacheGetRsp, hdr.req_id,
                    std::as_bytes(std::span<const uint8_t>(rsp)), 3000u);
                break;
            }
            case GpuIpcOpcode::BlobCachePutReq: {
                std::span<const uint8_t> key;
                std::span<const uint8_t> val;
                uint32_t ok = 0u;
                if (disk_cache_ && decode_blob_kv_payload(body, key, val)) {
                    ok = disk_cache_->put(key, val) ? 1u : 0u;
                }
                (void)send_message_locked_pipe(
                    GpuIpcOpcode::BlobCachePutRsp, hdr.req_id,
                    std::as_bytes(std::span<const uint32_t, 1>(&ok, 1)), 3000u);
                break;
            }
            case GpuIpcOpcode::BlobCacheLoadNamedReq: {
                std::string_view name;
                uint32_t max_b = 0u;
                std::span<const uint8_t> unused;
                std::vector<uint8_t> data;
                if (disk_cache_ && decode_named_blob_payload(body, name, max_b, unused)) {
                    const size_t cap = std::min<size_t>(max_b, kMaxBlobValueBytes);
                    data = disk_cache_->load_named_blob(name, cap);
                    if (data.size() > kMaxBlobValueBytes) {
                        data.clear();
                    }
                }
                (void)send_message_locked_pipe(
                    GpuIpcOpcode::BlobCacheLoadNamedRsp, hdr.req_id,
                    std::as_bytes(std::span<const uint8_t>(data)), 5000u);
                break;
            }
            case GpuIpcOpcode::BlobCacheSaveNamedReq: {
                std::string_view name;
                uint32_t unused_max = 0u;
                std::span<const uint8_t> data;
                uint32_t ok = 0u;
                if (disk_cache_ && decode_named_blob_payload(body, name, unused_max, data)) {
                    ok = disk_cache_->save_named_blob(name, data) ? 1u : 0u;
                }
                (void)send_message_locked_pipe(
                    GpuIpcOpcode::BlobCacheSaveNamedRsp, hdr.req_id,
                    std::as_bytes(std::span<const uint32_t, 1>(&ok, 1)), 5000u);
                break;
            }
            default:
                break;
        }
    }

    abort_all_pending_rpcs();
}

void GpuWorkerSupervisor::watch_loop() noexcept {
    while (!shutting_down_.load(std::memory_order_acquire)) {
        HANDLE proc_h = nullptr;
        {
            std::lock_guard lock(session_mu_);
            proc_h = worker_.process_handle();
        }
        if (proc_h == nullptr) {
            HANDLE waits[2] = {stop_event_, worker_changed_event_};
            const DWORD rc = WaitForMultipleObjects(2u, waits, FALSE, 200u);
            if (rc == WAIT_OBJECT_0 || shutting_down_.load(std::memory_order_acquire)) {
                break;
            }
            continue;
        }

        HANDLE waits[3] = {stop_event_, proc_h, worker_changed_event_};
        const DWORD rc = WaitForMultipleObjects(3u, waits, FALSE, INFINITE);
        if (rc == WAIT_OBJECT_0 || shutting_down_.load(std::memory_order_acquire)) {
            break;
        }
        if (rc != WAIT_OBJECT_0 + 1u) {
            continue;
        }

        // Unexpected worker process termination! Unwind active ASG slots immediately.
        if (auto* asg = asg_device_.load(std::memory_order_acquire); asg != nullptr) {
            asg->set_accepting_creates(false);
            asg->fail_all_active_contexts(32u); // EPIPE
        }

        stop_active_worker_session(/*send_shutdown_rpc=*/false);
        frame_receiver_.reset();

        if (shutting_down_.load(std::memory_order_acquire)) {
            break;
        }

        RestartAction action = RestartAction::HaltWithBanner;
        {
            std::lock_guard lock(state_mu_);
            const bool any_vk_active =
                vulkan_active_.load(std::memory_order_acquire) ||
                angle_vulkan_active_.load(std::memory_order_acquire);
            action = circuit_breaker_.on_crash(steady_now_ms(), any_vk_active);
        }

        if (action == RestartAction::HaltWithBanner) {
            halted_.store(true, std::memory_order_release);
            {
                std::lock_guard lock(state_mu_);
                banner_message_ = "GPU worker stopped after repeated crashes; restart instance.";
            }
            std::fprintf(stderr, "[QivGpuSupervisor] Circuit breaker tripped: halting GPU worker\n");
            break;
        }

        if (action == RestartAction::FallbackAngleOnly) {
            post_crash_fallback_active_.store(true, std::memory_order_release);
        }
        const bool in_fallback = post_crash_fallback_active_.load(std::memory_order_acquire);
        const bool next_vk =
            in_fallback
                ? false
                : vulkan_active_.load(std::memory_order_acquire);
        const qiv::gfx::AngleSubBackend next_angle_sub =
            in_fallback
                ? qiv::gfx::AngleSubBackend::D3D11
                : cfg_.angle_sub_backend;

        auto respawn = spawn_and_handshake(next_vk, next_angle_sub, in_fallback);
        if (!respawn.has_value()) {
            halted_.store(true, std::memory_order_release);
            {
                std::lock_guard lock(state_mu_);
                banner_message_ = "GPU worker failed to restart: " + respawn.error();
            }
            std::fprintf(stderr, "[QivGpuSupervisor] Worker respawn failed: %s\n", respawn.error().c_str());
            break;
        }

        const uint32_t restarts = restart_count_.fetch_add(1u, std::memory_order_acq_rel) + 1u;
        {
            std::lock_guard lock(state_mu_);
            banner_message_ =
                (action == RestartAction::FallbackAngleOnly)
                    ? "GPU worker restarted in ANGLE-only fallback mode."
                    : ("GPU worker recovered (restart #" + std::to_string(restarts) + ").");
        }
        std::fprintf(stderr, "[QivGpuSupervisor] Recovered GPU worker (pid=%lu, restarts=%u)\n",
                     static_cast<unsigned long>(worker_pid_.load(std::memory_order_acquire)),
                     restarts);

        if (auto* asg = asg_device_.load(std::memory_order_acquire); asg != nullptr) {
            asg->set_accepting_creates(true);
        }
    }
}

GpuWorkerTelemetry GpuWorkerSupervisor::telemetry_snapshot() noexcept {
    GpuWorkerTelemetry out{};
    if (disk_cache_) {
        out.shader_cache_hits = disk_cache_->hit_count();
        out.shader_cache_puts = disk_cache_->put_count();
        out.shader_cache_bytes = disk_cache_->total_bytes();
    }
    std::vector<uint8_t> body;
    if (send_rpc_and_wait(
            GpuIpcOpcode::QueryTelemetryReq, {}, GpuIpcOpcode::QueryTelemetryRsp, body, 1000u)) {
        TelemetryRspPayload wire{};
        if (decode_gpu_ipc_pod(body, wire)) {
            out.cpu_readbacks = wire.cpu_readbacks;
            out.sw_lock_readbacks = wire.sw_lock_readbacks;
            out.transcoded_textures = wire.transcoded_textures;
            out.transcoded_vram_saved = wire.transcoded_vram_saved;
            out.vk_submissions = wire.vk_submissions;
            out.async_pipeline_compiles = wire.async_pipeline_compiles;
            out.vk_active_sessions = wire.vk_active_sessions;
            out.vk_live_handles = wire.vk_live_handles;
            out.vk_active_uid_devices = wire.vk_active_uid_devices;
            out.active_contexts = wire.active_contexts;
            out.vk_pipeline_cache_loaded = (wire.vk_pipeline_cache_loaded != 0u);
        }
    }
    return out;
}

void GpuWorkerSupervisor::request_telemetry_refresh() noexcept {
    if (shutting_down_.load(std::memory_order_acquire) || halted_.load(std::memory_order_acquire)) {
        return;
    }
    {
        std::lock_guard lock(telemetry_mu_);
        telemetry_refresh_requested_ = true;
    }
    telemetry_cv_.notify_one();
}

GpuWorkerTelemetry GpuWorkerSupervisor::cached_telemetry_snapshot() const noexcept {
    GpuWorkerTelemetry out{};
    {
        std::lock_guard lock(telemetry_mu_);
        out = cached_telemetry_;
    }
    if (disk_cache_) {
        out.shader_cache_hits = disk_cache_->hit_count();
        out.shader_cache_puts = disk_cache_->put_count();
        out.shader_cache_bytes = disk_cache_->total_bytes();
    }
    return out;
}

void GpuWorkerSupervisor::telemetry_loop() noexcept {
    for (;;) {
        {
            std::unique_lock lock(telemetry_mu_);
            telemetry_cv_.wait(lock, [&]() {
                return telemetry_refresh_requested_ ||
                       shutting_down_.load(std::memory_order_acquire);
            });
            if (shutting_down_.load(std::memory_order_acquire)) {
                break;
            }
            telemetry_refresh_requested_ = false;
        }
        if (halted_.load(std::memory_order_acquire)) {
            continue;
        }
        const GpuWorkerTelemetry snap = telemetry_snapshot();
        {
            std::lock_guard lock(telemetry_mu_);
            cached_telemetry_ = snap;
        }
    }
}

std::expected<SandboxSelfTestRspPayload, std::string> GpuWorkerSupervisor::run_sandbox_self_test() noexcept {
    std::vector<uint8_t> body;
    if (!send_rpc_and_wait(
            GpuIpcOpcode::SandboxSelfTestReq, {}, GpuIpcOpcode::SandboxSelfTestRsp, body, 5000u)) {
        return std::unexpected("SandboxSelfTestReq failed or timed out");
    }
    SandboxSelfTestRspPayload rsp{};
    if (!decode_gpu_ipc_pod(body, rsp)) {
        return std::unexpected("SandboxSelfTestRsp malformed");
    }
    return rsp;
}

bool GpuWorkerSupervisor::terminate_worker_for_test() noexcept {
    std::lock_guard lock(session_mu_);
    return worker_.terminate_now(0xDEADu);
}

std::expected<void, uint32_t> GpuWorkerSupervisor::on_open_ctx(
    uint32_t ctx_id,
    uint32_t flags,
    qiv::devices::GuestPrincipal principal,
    HANDLE section_handle,
    HANDLE wake_event) {
    if (halted_.load(std::memory_order_acquire) || section_handle == nullptr || wake_event == nullptr) {
        return std::unexpected(11u); // EAGAIN
    }

    HANDLE remote_sec = nullptr;
    HANDLE remote_evt = nullptr;
    HANDLE worker_proc_copy = nullptr;
    uint64_t start_gen = 0ULL;
    {
        std::lock_guard lock(session_mu_);
        if (!worker_.valid()) {
            return std::unexpected(11u); // EAGAIN
        }
        start_gen = worker_gen_.load(std::memory_order_acquire);
        if (DuplicateHandle(
                GetCurrentProcess(), section_handle,
                worker_.process_handle(), &remote_sec,
                FILE_MAP_READ | FILE_MAP_WRITE, FALSE, 0u) == FALSE) {
            return std::unexpected(11u);
        }
        if (DuplicateHandle(
                GetCurrentProcess(), wake_event,
                worker_.process_handle(), &remote_evt,
                EVENT_MODIFY_STATE | SYNCHRONIZE, FALSE, 0u) == FALSE) {
            (void)DuplicateHandle(
                worker_.process_handle(), remote_sec, nullptr, nullptr, 0u, FALSE, DUPLICATE_CLOSE_SOURCE);
            return std::unexpected(11u);
        }
        // Keep a short-lived duplicate handle to worker process ONLY for rollback if IPC send fails.
        (void)DuplicateHandle(
            GetCurrentProcess(), worker_.process_handle(),
            GetCurrentProcess(), &worker_proc_copy,
            PROCESS_DUP_HANDLE, FALSE, 0u);
    }

    OpenCtxReqPayload req{};
    req.ctx_id = ctx_id;
    req.flags = flags;
    req.uid = principal.uid;
    req.tgid = principal.tgid;
    req.remote_section_handle = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(remote_sec));
    req.remote_wake_event = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(remote_evt));

    std::vector<uint8_t> rsp_body;
    bool sent = false;
    const bool ok = send_rpc_and_wait(
        GpuIpcOpcode::OpenCtxReq,
        std::as_bytes(std::span<const OpenCtxReqPayload, 1>(&req, 1)),
        GpuIpcOpcode::OpenCtxRsp,
        rsp_body,
        5000u,
        &sent);
    if (!ok) {
        // Only rollback remote handles when the send itself failed before reaching the worker;
        // once transmitted, the worker (or OS teardown on crash) owns those handle values.
        if (!sent && worker_proc_copy != nullptr) {
            (void)DuplicateHandle(worker_proc_copy, remote_sec, nullptr, nullptr, 0u, FALSE, DUPLICATE_CLOSE_SOURCE);
            (void)DuplicateHandle(worker_proc_copy, remote_evt, nullptr, nullptr, 0u, FALSE, DUPLICATE_CLOSE_SOURCE);
        } else if (sent && !shutting_down_.load(std::memory_order_acquire)) {
            // Worker accepted the pipe write yet timed out without acknowledging the duplicated
            // 4 MiB section handle; terminate the wedged generation so watch_loop() reclaims
            // the commit and respawns cleanly.
            std::lock_guard slock(session_mu_);
            if (worker_gen_.load(std::memory_order_acquire) == start_gen &&
                worker_.valid() &&
                WaitForSingleObject(worker_.process_handle(), 0u) == WAIT_TIMEOUT) {
                (void)worker_.terminate_now(0xDEAD1u);
            }
        }
        if (worker_proc_copy != nullptr) {
            CloseHandle(worker_proc_copy);
        }
        return std::unexpected(32u); // EPIPE
    }
    if (worker_proc_copy != nullptr) {
        CloseHandle(worker_proc_copy);
    }

    OpenCtxRspPayload rsp{};
    if (!decode_gpu_ipc_pod(rsp_body, rsp)) {
        return std::unexpected(22u);
    }
    if (rsp.status_errno != 0u) {
        return std::unexpected(rsp.status_errno);
    }
    return {};
}

void GpuWorkerSupervisor::on_close_ctx(uint32_t ctx_id) noexcept {
    CtxIdPayload req{ctx_id, 0u};
    std::vector<uint8_t> ignored;
    (void)send_rpc_and_wait(
        GpuIpcOpcode::CloseCtxReq,
        std::as_bytes(std::span<const CtxIdPayload, 1>(&req, 1)),
        GpuIpcOpcode::CloseCtxRsp,
        ignored,
        3000u);
}

bool GpuWorkerSupervisor::on_query_memtrack(
    uint32_t uid,
    uint64_t& out_gl_bytes,
    uint64_t& out_gfx_bytes) noexcept {
    out_gl_bytes = 0ULL;
    out_gfx_bytes = 0ULL;
    QueryMemtrackReqPayload req{uid, 0u};
    std::vector<uint8_t> rsp_body;
    if (!send_rpc_and_wait(
            GpuIpcOpcode::QueryMemtrackReq,
            std::as_bytes(std::span<const QueryMemtrackReqPayload, 1>(&req, 1)),
            GpuIpcOpcode::QueryMemtrackRsp,
            rsp_body,
            2000u)) {
        return false;
    }
    QueryMemtrackRspPayload rsp{};
    if (!decode_gpu_ipc_pod(rsp_body, rsp) || rsp.ok == 0u) {
        return false;
    }
    out_gl_bytes = rsp.gl_bytes;
    out_gfx_bytes = rsp.gfx_bytes;
    return true;
}

bool GpuWorkerSupervisor::get_adapter_luid(LUID& out_luid) const noexcept {
    std::lock_guard lock(state_mu_);
    out_luid = active_luid_;
    return true;
}

qiv::gfx::ColorBufferAuthResult GpuWorkerSupervisor::authorize_color_buffer(
    uint32_t color_buffer,
    const qiv::gfx::ColorBufferToken& token) const noexcept {
    AuthorizeCbReqPayload req{};
    req.color_buffer_id = color_buffer;
    std::memcpy(req.token, token.bytes.data(), sizeof(req.token));
    std::vector<uint8_t> rsp_body;
    if (!send_rpc_and_wait(
            GpuIpcOpcode::AuthorizeCbReq,
            std::as_bytes(std::span<const AuthorizeCbReqPayload, 1>(&req, 1)),
            GpuIpcOpcode::VideoCopyRsp,
            rsp_body,
            3000u)) {
        return qiv::gfx::ColorBufferAuthResult::NotFound;
    }
    VideoCopyRspPayload rsp{};
    if (!decode_gpu_ipc_pod(rsp_body, rsp)) {
        return qiv::gfx::ColorBufferAuthResult::NotFound;
    }
    return static_cast<qiv::gfx::ColorBufferAuthResult>(
        decode_valid_color_buffer_auth_result(rsp.auth_result));
}

HANDLE GpuWorkerSupervisor::get_or_dup_video_handle(HANDLE host_shared_handle) noexcept {
    if (host_shared_handle == nullptr || host_shared_handle == INVALID_HANDLE_VALUE) {
        return nullptr;
    }
    std::lock_guard vlock(video_mu_);
    if (auto it = video_remote_handles_.find(host_shared_handle); it != video_remote_handles_.end()) {
        return it->second;
    }
    HANDLE remote = nullptr;
    {
        std::lock_guard slock(session_mu_);
        if (!worker_.valid()) {
            return nullptr;
        }
        if (DuplicateHandle(
                GetCurrentProcess(), host_shared_handle,
                worker_.process_handle(), &remote,
                0u, FALSE, DUPLICATE_SAME_ACCESS) == FALSE) {
            return nullptr;
        }
    }
    video_remote_handles_[host_shared_handle] = remote;
    return remote;
}

qiv::gfx::ColorBufferAuthResult GpuWorkerSupervisor::copy_video_shared_to_color_buffer(
    uint32_t color_buffer,
    const qiv::gfx::ColorBufferToken& token,
    HANDLE shared_nt_handle,
    uint32_t src_w,
    uint32_t src_h) noexcept {
    HANDLE remote = get_or_dup_video_handle(shared_nt_handle);
    if (remote == nullptr) {
        return qiv::gfx::ColorBufferAuthResult::NotFound;
    }
    VideoCopyReqPayload req{};
    req.color_buffer_id = color_buffer;
    req.width = src_w;
    req.height = src_h;
    std::memcpy(req.token, token.bytes.data(), sizeof(req.token));
    req.remote_shared_handle = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(remote));

    std::vector<uint8_t> rsp_body;
    if (!send_rpc_and_wait(
            GpuIpcOpcode::CopyVideoToCbReq,
            std::as_bytes(std::span<const VideoCopyReqPayload, 1>(&req, 1)),
            GpuIpcOpcode::VideoCopyRsp,
            rsp_body,
            5000u)) {
        return qiv::gfx::ColorBufferAuthResult::NotFound;
    }
    VideoCopyRspPayload rsp{};
    if (!decode_gpu_ipc_pod(rsp_body, rsp)) {
        return qiv::gfx::ColorBufferAuthResult::NotFound;
    }
    return static_cast<qiv::gfx::ColorBufferAuthResult>(
        decode_valid_color_buffer_auth_result(rsp.auth_result));
}

qiv::gfx::ColorBufferAuthResult GpuWorkerSupervisor::copy_color_buffer_to_video_shared(
    uint32_t color_buffer,
    const qiv::gfx::ColorBufferToken& token,
    HANDLE dst_shared_nt_handle,
    uint32_t& out_w,
    uint32_t& out_h) noexcept {
    out_w = 0u;
    out_h = 0u;
    HANDLE remote = get_or_dup_video_handle(dst_shared_nt_handle);
    if (remote == nullptr) {
        return qiv::gfx::ColorBufferAuthResult::NotFound;
    }
    VideoCopyReqPayload req{};
    req.color_buffer_id = color_buffer;
    std::memcpy(req.token, token.bytes.data(), sizeof(req.token));
    req.remote_shared_handle = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(remote));

    std::vector<uint8_t> rsp_body;
    if (!send_rpc_and_wait(
            GpuIpcOpcode::CopyCbToVideoReq,
            std::as_bytes(std::span<const VideoCopyReqPayload, 1>(&req, 1)),
            GpuIpcOpcode::VideoCopyRsp,
            rsp_body,
            5000u)) {
        return qiv::gfx::ColorBufferAuthResult::NotFound;
    }
    VideoCopyRspPayload rsp{};
    if (!decode_gpu_ipc_pod(rsp_body, rsp)) {
        return qiv::gfx::ColorBufferAuthResult::NotFound;
    }
    out_w = rsp.width;
    out_h = rsp.height;
    return static_cast<qiv::gfx::ColorBufferAuthResult>(
        decode_valid_color_buffer_auth_result(rsp.auth_result));
}

void GpuWorkerSupervisor::evict_video_shared_handle(HANDLE shared_nt_handle) noexcept {
    HANDLE remote = nullptr;
    {
        std::lock_guard vlock(video_mu_);
        if (auto it = video_remote_handles_.find(shared_nt_handle); it != video_remote_handles_.end()) {
            remote = it->second;
            video_remote_handles_.erase(it);
        }
    }
    if (remote != nullptr) {
        EvictVideoHandlePayload pkt{static_cast<uint64_t>(reinterpret_cast<uintptr_t>(remote))};
        (void)send_message_locked_pipe(
            GpuIpcOpcode::EvictVideoHandle,
            0ULL,
            std::as_bytes(std::span<const EvictVideoHandlePayload, 1>(&pkt, 1)),
            1000u);
    }
}

} // namespace qiv::gpu_worker

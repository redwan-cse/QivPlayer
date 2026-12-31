// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <qiv/gfx/gpu_worker_ipc_wire.hpp>
#include "devices/qiv_asg.hpp"
#include "gfx/angle_backend.hpp"
#include "gfx/gfx_backend_choice.hpp"
#include "gfx/shader_disk_cache.hpp"
#include "gfx/video_cb_importer.hpp"
#include "gpu_worker/dxgi_frame_receiver.hpp"
#include "gpu_worker/gpu_sandbox.hpp"
#include "gpu_worker/gpu_worker_ipc.hpp"

#include <Windows.h>
#include <d3d11.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <expected>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace qiv::gpu_worker {

enum class RestartAction : uint8_t {
    Restart = 0u,
    FallbackAngleOnly = 1u,
    HaltWithBanner = 2u,
};

// Pure sliding-window circuit breaker:
// - Allows up to 3 restarts in any 60 s window.
// - 4th crash inside 60 s falls back to ANGLE-only if Vulkan was active, else halts.
// - Next crash inside 60 s after fallback halts with user-visible banner.
class RestartCircuitBreaker {
public:
    static constexpr uint64_t kWindowMs = 60000ULL;
    static constexpr size_t kMaxRestartsInWindow = 3u;

    [[nodiscard]] RestartAction on_crash(uint64_t now_ms, bool vulkan_active) noexcept;
    void reset() noexcept;

private:
    std::deque<uint64_t> recent_crash_ms_;
    bool fell_back_to_angle_ = false;
};

struct GpuWorkerConfig {
    ID3D11Device* ui_d3d_device = nullptr;
    LUID adapter_luid{};
    qiv::gfx::FramePresenter* presenter = nullptr;
    std::filesystem::path shader_cache_dir;
    uint64_t shader_cache_max_bytes = qiv::gfx::ShaderDiskCache::kDefaultMaxBytes;
    bool enable_vulkan = false;
    qiv::gfx::AngleSubBackend angle_sub_backend = qiv::gfx::AngleSubBackend::Auto;
    bool enable_sandbox = true;
    std::filesystem::path worker_exe_path;
};

struct GpuWorkerTelemetry {
    uint64_t cpu_readbacks = 0ULL;
    uint64_t sw_lock_readbacks = 0ULL;
    uint64_t transcoded_textures = 0ULL;
    uint64_t transcoded_vram_saved = 0ULL;
    uint64_t shader_cache_hits = 0ULL;
    uint64_t shader_cache_puts = 0ULL;
    uint64_t shader_cache_bytes = 0ULL;
    uint64_t vk_submissions = 0ULL;
    uint64_t async_pipeline_compiles = 0ULL;
    uint32_t vk_active_sessions = 0u;
    uint32_t vk_live_handles = 0u;
    uint32_t vk_active_uid_devices = 0u;
    uint32_t active_contexts = 0u;
    bool vk_pipeline_cache_loaded = false;
};

// Host-side supervisor owning the Low-IL sandboxed qiv_gpu_worker.exe process,
// private DACL named pipe, brokered ShaderDiskCache, triple-buffered DXGI receiver,
// crash-recovery watchdog, and cross-process video handle bridge.
class GpuWorkerSupervisor final : public qiv::devices::IAsgExternalWorker,
                                  public qiv::gfx::IVideoColorBufferImporter {
public:
    ~GpuWorkerSupervisor() override;

    GpuWorkerSupervisor(const GpuWorkerSupervisor&) = delete;
    GpuWorkerSupervisor& operator=(const GpuWorkerSupervisor&) = delete;

    [[nodiscard]] static std::expected<std::unique_ptr<GpuWorkerSupervisor>, std::string> create(
        const GpuWorkerConfig& cfg);

    void attach_asg_device(qiv::devices::QivAsgDevice* asg) noexcept;
    void shutdown() noexcept;

    [[nodiscard]] uint32_t restart_count() const noexcept {
        return restart_count_.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool is_halted() const noexcept {
        return halted_.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool vulkan_active() const noexcept {
        return vulkan_active_.load(std::memory_order_acquire);
    }
    [[nodiscard]] uint32_t guest_vk_api_version() const noexcept {
        return guest_vk_api_version_.load(std::memory_order_acquire);
    }
    [[nodiscard]] uint32_t guest_gles_version() const noexcept {
        return guest_gles_version_.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool angle_vulkan_active() const noexcept {
        return angle_vulkan_active_.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool parallel_shader_compile_active() const noexcept {
        return parallel_shader_compile_active_.load(std::memory_order_acquire);
    }
    [[nodiscard]] std::string renderer_label() const;
    [[nodiscard]] std::string banner_message() const;
    [[nodiscard]] DWORD worker_pid() const noexcept {
        return worker_pid_.load(std::memory_order_acquire);
    }
    [[nodiscard]] uint32_t worker_integrity_rid() const noexcept {
        return worker_integrity_rid_.load(std::memory_order_acquire);
    }
    [[nodiscard]] GpuWorkerTelemetry telemetry_snapshot() noexcept;
    void request_telemetry_refresh() noexcept;
    [[nodiscard]] GpuWorkerTelemetry cached_telemetry_snapshot() const noexcept;

    // Live sandbox confinement self-test RPC (verifies Low IL, no child spawn, no write-up, no parent open).
    [[nodiscard]] std::expected<SandboxSelfTestRspPayload, std::string> run_sandbox_self_test() noexcept;

    // Test hook: abruptly kills qiv_gpu_worker.exe to exercise crash recovery & context unwind.
    [[nodiscard]] bool terminate_worker_for_test() noexcept;

    // IAsgExternalWorker
    [[nodiscard]] std::expected<void, uint32_t> on_open_ctx(
        uint32_t ctx_id,
        uint32_t flags,
        qiv::devices::GuestPrincipal principal,
        HANDLE section_handle,
        HANDLE wake_event) override;
    void on_close_ctx(uint32_t ctx_id) noexcept override;
    [[nodiscard]] bool on_query_memtrack(
        uint32_t uid,
        uint64_t& out_gl_bytes,
        uint64_t& out_gfx_bytes) noexcept override;

    // IVideoColorBufferImporter
    [[nodiscard]] bool get_adapter_luid(LUID& out_luid) const noexcept override;
    [[nodiscard]] qiv::gfx::ColorBufferAuthResult authorize_color_buffer(
        uint32_t color_buffer,
        const qiv::gfx::ColorBufferToken& token) const noexcept override;
    [[nodiscard]] qiv::gfx::ColorBufferAuthResult copy_video_shared_to_color_buffer(
        uint32_t color_buffer,
        const qiv::gfx::ColorBufferToken& token,
        HANDLE shared_nt_handle,
        uint32_t src_w,
        uint32_t src_h) noexcept override;
    [[nodiscard]] qiv::gfx::ColorBufferAuthResult copy_color_buffer_to_video_shared(
        uint32_t color_buffer,
        const qiv::gfx::ColorBufferToken& token,
        HANDLE dst_shared_nt_handle,
        uint32_t& out_w,
        uint32_t& out_h) noexcept override;
    void evict_video_shared_handle(HANDLE shared_nt_handle) noexcept override;

private:
    struct PendingRpc {
        std::mutex mu;
        std::condition_variable cv;
        bool done = false;
        bool aborted = false;
        uint32_t rsp_opcode = 0u;
        std::vector<uint8_t> rsp_body;
    };

    explicit GpuWorkerSupervisor(const GpuWorkerConfig& cfg);

    [[nodiscard]] std::expected<void, std::string> spawn_and_handshake(
        bool enable_vulkan,
        qiv::gfx::AngleSubBackend angle_sub_backend,
        bool post_crash_fallback = false);
    void stop_active_worker_session(bool send_shutdown_rpc) noexcept;
    void reader_loop() noexcept;
    void watch_loop() noexcept;
    void telemetry_loop() noexcept;
    void abort_all_pending_rpcs() noexcept;

    [[nodiscard]] bool send_message_locked_pipe(
        GpuIpcOpcode opcode,
        uint64_t req_id,
        std::span<const std::byte> body,
        uint32_t timeout_ms = 3000u) const noexcept;

    [[nodiscard]] bool send_rpc_and_wait(
        GpuIpcOpcode req_op,
        std::span<const std::byte> body,
        GpuIpcOpcode expected_rsp_op,
        std::vector<uint8_t>& out_rsp_body,
        uint32_t timeout_ms = 5000u,
        bool* out_sent = nullptr) const noexcept;

    [[nodiscard]] HANDLE get_or_dup_video_handle(HANDLE host_shared_handle) noexcept;

    GpuWorkerConfig cfg_;
    std::shared_ptr<qiv::gfx::ShaderDiskCache> disk_cache_;
    DxgiFrameReceiver frame_receiver_;

    HANDLE stop_event_ = nullptr;
    HANDLE worker_changed_event_ = nullptr;
    mutable HANDLE pipe_cancel_event_ = nullptr;
    std::atomic<bool> shutting_down_{false};
    std::atomic<bool> halted_{false};
    std::atomic<bool> vulkan_active_{false};
    std::atomic<uint32_t> guest_vk_api_version_{0u};
    std::atomic<uint32_t> guest_gles_version_{0x30000u};
    std::atomic<bool> angle_vulkan_active_{false};
    std::atomic<bool> parallel_shader_compile_active_{false};
    std::atomic<bool> post_crash_fallback_active_{false};
    std::atomic<uint32_t> restart_count_{0u};
    std::atomic<DWORD> worker_pid_{0u};
    std::atomic<uint32_t> worker_integrity_rid_{0u};
    std::atomic<uint64_t> worker_gen_{0ULL};
    mutable std::atomic<uint64_t> next_req_id_{1ULL};
    std::atomic<uint64_t> nonce_counter_{1ULL};

    std::atomic<qiv::devices::QivAsgDevice*> asg_device_{nullptr};

    mutable std::mutex state_mu_;
    LUID active_luid_{};
    std::string renderer_label_;
    std::string banner_message_;
    RestartCircuitBreaker circuit_breaker_;

    mutable std::mutex session_mu_;
    SandboxedWorkerProcess worker_;
    mutable GpuIpcPipe pipe_;
    std::thread reader_thread_;
    std::thread watch_thread_;
    std::thread telemetry_thread_;

    mutable std::mutex telemetry_mu_;
    std::condition_variable telemetry_cv_;
    bool telemetry_refresh_requested_ = false;
    GpuWorkerTelemetry cached_telemetry_{};

    mutable std::mutex send_mu_;
    mutable std::mutex rpc_mu_;
    mutable std::unordered_map<uint64_t, std::shared_ptr<PendingRpc>> pending_rpcs_;

    std::mutex video_mu_;
    std::unordered_map<HANDLE, HANDLE> video_remote_handles_;
};

} // namespace qiv::gpu_worker

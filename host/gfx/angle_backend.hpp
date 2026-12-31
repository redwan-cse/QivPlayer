// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include "devices/qiv_asg.hpp"
#include "gfx/angle_api.hpp"
#include "gfx/color_buffer_token.hpp"
#include "gfx/gfx_backend_choice.hpp"
#include "gfx/shader_disk_cache.hpp"
#include "gfx/texture_transcoder.hpp"
#include "gfx/video_cb_importer.hpp"

#include <Windows.h>
#include <d3d11_1.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace qiv::gfx {

// Returns the ordered, canonicalized directories searched for libEGL.dll / libGLESv2.dll.
// In production/default builds (QIV_DEV_ANGLE_FALLBACK OFF) this returns ONLY the executable
// directory unless an explicit non-empty override_dir is supplied.
[[nodiscard]] std::vector<std::filesystem::path> build_angle_search_dirs(
    const std::filesystem::path& override_dir = {});

[[nodiscard]] std::string format_missing_angle_error(
    const std::vector<std::filesystem::path>& searched_dirs);

enum class VkCopyAcquireStatus : uint8_t {
    Ok = 0,
    Timeout,
    Abandoned,
    DeviceRemoved,
    Invalid,
};

enum class VkCopyState : uint8_t {
    None = 0u,
    Pending = 1u,
    Ok = 2u,
    Failed = 3u,
};

// Optional test-only hooks passed via AngleBackend::create() configuration (never environment variables).
struct AngleVkCopyTestHooks {
    std::function<void(uint32_t color_buffer, uint64_t ticket)> before_copy;
    std::function<std::optional<VkCopyAcquireStatus>(uint32_t color_buffer, uint64_t ticket)> override_acquire;
    std::function<bool()> before_video_copy_transfer;
    std::function<bool()> force_vk_wait_timeout;
    bool fail_vk_post_init = false;
};

struct PublishedFrame {
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
    Microsoft::WRL::ComPtr<IDXGIKeyedMutex> keyed_mutex;
    uint32_t width = 0;
    uint32_t height = 0;
    uint64_t frame_seq = 0;
    bool y_inverted = false;
};

// Thread-safe publisher bridging RenderThread (ANGLE D3D11) to UI thread (D3D11Compositor).
// Holding ComPtrs inside PublishedFrame guarantees safe concurrent resize/teardown.
class FramePresenter {
public:
    using PublishCallback = std::function<void(const PublishedFrame&)>;

    void publish(PublishedFrame frame) noexcept;
    [[nodiscard]] PublishedFrame latest() const noexcept;
    void set_publish_callback(PublishCallback cb);
    [[nodiscard]] uint64_t presented_frame_count() const noexcept {
        return frame_count_.load(std::memory_order_acquire);
    }

private:
    mutable std::mutex mutex_;
    PublishedFrame latest_{};
    PublishCallback on_publish_;
    std::atomic<uint64_t> frame_count_{0};
};

// Per-guest-process handle ownership table shared across all ASG threads of the same
// kernel-authenticated guest tgid (prevents cross-thread handle errors in multi-threaded
// Android processes while preserving full SIGKILL reclamation when the last slot closes).
struct ProcessResourceGroup {
    uint64_t group_id = 0ULL;
    uint64_t owner_pid = 0ULL;
    qiv::devices::GuestPrincipal principal{};
    uint32_t active_sessions = 0u;
    std::unordered_set<uint32_t> owned_contexts;
    std::unordered_set<uint32_t> owned_surfaces;
    std::unordered_map<uint32_t, uint32_t> held_color_buffers;
    std::unordered_set<uint32_t> owned_images;
    std::unordered_set<uint64_t> owned_syncs;
};

enum class AngleObjectKind : uint8_t {
    ColorBuffer = 0,
    WindowSurface,
    GlContext,
    EglImage,
};

struct UidUsage {
    uint32_t color_buffers = 0u;
    uint32_t window_surfaces = 0u;
    uint32_t gl_contexts = 0u;
    uint32_t images = 0u;

    [[nodiscard]] constexpr bool empty() const noexcept {
        return color_buffers == 0u && window_surfaces == 0u && gl_contexts == 0u && images == 0u;
    }
};

struct AngleQuotaLimits {
    struct Bucket {
        uint32_t total = 0u;
        uint32_t reserved_for_system = 0u;
        uint32_t per_app_uid = 0u;
    };

    Bucket color_buffers{4096u, 1024u, 512u};
    Bucket window_surfaces{1024u, 256u, 64u};
    Bucket gl_contexts{512u, 128u, 64u};
    Bucket egl_images{4096u, 1024u, 512u};
};

// Per-uid + system-reserve quota tracker for ANGLE/renderControl host objects.
// Externally synchronized by AngleBackend::obj_mutex_ (or standalone in unit tests).
class AngleResourceQuota {
public:
    AngleResourceQuota() noexcept = default;
    explicit AngleResourceQuota(AngleQuotaLimits limits) noexcept : limits_(limits) {}

    [[nodiscard]] bool can_acquire(AngleObjectKind kind, uint32_t charged_uid) const noexcept;
    [[nodiscard]] bool is_pool_full(AngleObjectKind kind, uint32_t charged_uid) const noexcept;
    [[nodiscard]] bool try_acquire(AngleObjectKind kind, uint32_t charged_uid) noexcept;
    void release(AngleObjectKind kind, uint32_t charged_uid) noexcept;
    void clear() noexcept;

    void set_limits(AngleQuotaLimits limits) noexcept { limits_ = limits; }
    [[nodiscard]] AngleQuotaLimits limits() const noexcept { return limits_; }
    [[nodiscard]] UidUsage uid_usage(uint32_t uid) const noexcept;
    [[nodiscard]] uint32_t system_used(AngleObjectKind kind) const noexcept;
    [[nodiscard]] uint32_t app_used(AngleObjectKind kind) const noexcept;
    [[nodiscard]] uint32_t total_used(AngleObjectKind kind) const noexcept;
    [[nodiscard]] size_t tracked_uid_count() const noexcept { return per_uid_.size(); }

private:
    struct BucketState {
        uint32_t system_used = 0u;
        uint32_t app_used = 0u;
    };

    [[nodiscard]] const AngleQuotaLimits::Bucket& bucket_limit(AngleObjectKind kind) const noexcept;
    [[nodiscard]] const BucketState& bucket_state(AngleObjectKind kind) const noexcept;
    [[nodiscard]] BucketState& bucket_state(AngleObjectKind kind) noexcept;
    [[nodiscard]] static uint32_t& usage_field(UidUsage& usage, AngleObjectKind kind) noexcept;
    [[nodiscard]] static uint32_t usage_field(const UidUsage& usage, AngleObjectKind kind) noexcept;

    AngleQuotaLimits limits_{};
    std::array<BucketState, 4> buckets_{};
    std::unordered_map<uint32_t, UidUsage> per_uid_;
};

// Zero-copy ANGLE D3D11 backend bound directly to QivPlayer's ID3D11Device via
// eglCreateDeviceANGLE(EGL_D3D11_DEVICE_ANGLE), EGL_D3D_TEXTURE_ANGLE (0x33A3),
// and EGL_ANGLE_image_d3d11_texture (0x3484) for cross-process SurfaceFlinger/HWC3.
class AngleBackend final : public IVideoColorBufferImporter {
public:
    static constexpr size_t kSwapSlotCount = 3u;
    // Flag ORed into internal_format by Android Gralloc IAllocator so the first client
    // rcOpenColorBuffer() adopts the creation reference instead of leaking ref_count=1 forever.
    static constexpr uint32_t kColorBufferFlagPendingAdopt = 0x80000000u;

    ~AngleBackend() override;

    AngleBackend(const AngleBackend&) = delete;
    AngleBackend& operator=(const AngleBackend&) = delete;
    AngleBackend(AngleBackend&&) = delete;
    AngleBackend& operator=(AngleBackend&&) = delete;

    [[nodiscard]] static std::expected<std::unique_ptr<AngleBackend>, std::string> create(
        ID3D11Device* d3d11_device,
        FramePresenter* presenter,
        const std::filesystem::path& angle_dir_override = {},
        const std::filesystem::path& shader_cache_dir = {},
        uint64_t shader_cache_max_bytes = ShaderDiskCache::kDefaultMaxBytes,
        AngleVkCopyTestHooks vk_copy_test_hooks = {},
        std::shared_ptr<IBlobCacheStore> external_blob_cache = {},
        AngleSubBackend preferred_sub_backend = AngleSubBackend::Auto);

    [[nodiscard]] qiv::devices::RenderSessionFactory create_session_factory();

    [[nodiscard]] const AngleProcs& procs() const noexcept { return procs_; }
    [[nodiscard]] std::recursive_mutex& angle_mutex() noexcept { return angle_mutex_; }
    [[nodiscard]] QivEglDisplay display() const noexcept { return display_; }
    [[nodiscard]] const std::string& gl_renderer_string() const noexcept { return gl_renderer_; }
    [[nodiscard]] const std::string& gl_version_string() const noexcept { return gl_version_; }
    [[nodiscard]] uint32_t backed_gles_version() const noexcept { return backed_gles_version_; }
    [[nodiscard]] bool is_vulkan_backend() const noexcept { return angle_vulkan_active_; }
    [[nodiscard]] bool parallel_shader_compile_active() const noexcept {
        return parallel_shader_compile_active_;
    }
    void set_allow_post_fallback_es3_downgrade(bool allow) noexcept {
        allow_post_fallback_es3_downgrade_.store(allow, std::memory_order_release);
    }
    [[nodiscard]] bool allow_post_fallback_es3_downgrade() const noexcept {
        return allow_post_fallback_es3_downgrade_.load(std::memory_order_acquire);
    }
    [[nodiscard]] size_t pending_retired_vk_images() const noexcept;
    [[nodiscard]] uint64_t vk_images_destroyed_count() const noexcept {
        return vk_images_destroyed_count_.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool vk_xfer_in_flight_for_test() const noexcept;
    [[nodiscard]] uint64_t vk_xfer_skipped_while_in_flight_for_test() const noexcept {
        return vk_xfer_skipped_in_flight_.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool has_dedicated_angle_d3d11_device_for_test() const noexcept {
        return angle_device_ != nullptr;
    }

    // GPU frame presentation MUST remain strictly zero-copy (always 0).
    [[nodiscard]] uint64_t cpu_readback_count() const noexcept {
        return cpu_readback_count_.load(std::memory_order_acquire);
    }
    // Explicit software-lock readbacks via rcReadColorBuffer / glReadPixelsBuf are tracked separately.
    [[nodiscard]] uint64_t sw_lock_readback_count() const noexcept {
        return sw_lock_readback_count_.load(std::memory_order_acquire);
    }
    void note_sw_lock_readback() noexcept {
        sw_lock_readback_count_.fetch_add(1u, std::memory_order_relaxed);
    }

    // GPU compute ASTC/ETC2 -> BC1/BC3/BC7 texture transcoding (runs on dedicated
    // compute_device_ so ANGLE's D3D11 StateManager11 is never disturbed).
    [[nodiscard]] bool transcode_compressed_upload(
        uint32_t gl_internalformat,
        uint32_t width,
        uint32_t height,
        const void* data,
        uint32_t image_size,
        uint32_t& out_bc_gl_format,
        std::vector<uint8_t>& out_bc_bytes);
    [[nodiscard]] uint32_t map_compressed_gl_format(uint32_t gl_internalformat) const noexcept;
    [[nodiscard]] uint64_t transcoded_texture_count() const noexcept {
        return transcoder_ ? transcoder_->transcoded_count() : 0ULL;
    }
    [[nodiscard]] uint64_t transcoded_vram_saved_bytes() const noexcept {
        return transcoder_ ? transcoder_->vram_saved_bytes() : 0ULL;
    }
    [[nodiscard]] uint64_t shader_cache_hits() const noexcept {
        return shader_cache_ ? shader_cache_->hit_count() : 0ULL;
    }
    [[nodiscard]] uint64_t shader_cache_puts() const noexcept {
        return shader_cache_ ? shader_cache_->put_count() : 0ULL;
    }
    [[nodiscard]] uint64_t shader_cache_bytes() const noexcept {
        return shader_cache_ ? shader_cache_->total_bytes() : 0ULL;
    }
    void bind_thread_blob_cache() const noexcept;

    // Object leak telemetry helpers (thread-safe).
    [[nodiscard]] size_t color_buffer_count() const noexcept;
    [[nodiscard]] uint64_t uid_color_buffer_bytes(uint32_t uid) const noexcept;
    [[nodiscard]] std::vector<uint32_t> color_buffer_ids_for_uid(uint32_t uid) const;
    [[nodiscard]] size_t sync_count() const noexcept;
    [[nodiscard]] UidUsage uid_usage(uint32_t uid) const noexcept;
    [[nodiscard]] uint64_t color_buffer_auth_denials_count() const noexcept {
        return cb_auth_denials_.load(std::memory_order_acquire);
    }
    [[nodiscard]] uint64_t color_buffer_unheld_denials_count() const noexcept {
        return cb_unheld_denials_.load(std::memory_order_acquire);
    }
    [[nodiscard]] uint64_t session_token_kill_count() const noexcept {
        return session_token_kills_.load(std::memory_order_acquire);
    }
    void note_color_buffer_auth_denial() const noexcept {
        cb_auth_denials_.fetch_add(1ULL, std::memory_order_relaxed);
    }
    void note_color_buffer_unheld_denial() noexcept {
        cb_unheld_denials_.fetch_add(1ULL, std::memory_order_relaxed);
    }
    void note_session_token_kill() noexcept {
        session_token_kills_.fetch_add(1ULL, std::memory_order_relaxed);
    }
    void set_quota_limits_for_testing(AngleQuotaLimits limits) noexcept;
    using TokenRngFn = bool (*)(ColorBufferToken&) noexcept;
    void set_token_rng_for_testing(TokenRngFn fn) noexcept;
    // Immediately reclaims all dormant zero-ref ColorBuffers awaiting Binder handoff.
    void flush_dormant_color_buffers() noexcept;

    // Guest-process handle group lifecycle (caller holds angle_mutex_).
    [[nodiscard]] std::shared_ptr<ProcessResourceGroup> acquire_process_group_locked(
        uint64_t owner_pid,
        qiv::devices::GuestPrincipal principal = {});
    void release_process_group_locked(const std::shared_ptr<ProcessResourceGroup>& group);

    // renderControl / EGL host object operations (thread-safe across RenderThreads)
    [[nodiscard]] int32_t egl_initialize(int32_t* major, int32_t* minor) const noexcept;
    [[nodiscard]] int32_t egl_choose_config(uint32_t* configs, uint32_t max_configs) const noexcept;
    [[nodiscard]] int32_t egl_get_config_attrib(uint32_t config_id, int32_t attrib, int32_t* value) const noexcept;

    [[nodiscard]] uint32_t create_color_buffer(
        uint32_t width,
        uint32_t height,
        uint32_t internal_format,
        uint64_t creator_group_id = 0ULL,
        qiv::devices::GuestPrincipal caller = {},
        uint32_t on_behalf_uid = 0u,
        ColorBufferToken* out_token = nullptr);
    [[nodiscard]] int32_t open_color_buffer(uint32_t color_buffer, const ColorBufferToken& token);
    [[nodiscard]] ColorBufferAuthResult authorize_color_buffer(
        uint32_t color_buffer,
        const ColorBufferToken& token) const noexcept override;
    void close_color_buffer(uint32_t color_buffer);
    [[nodiscard]] bool destroy_unadopted_color_buffer(uint32_t color_buffer, uint64_t creator_group_id);
    void destroy_color_buffer(uint32_t color_buffer);

    [[nodiscard]] int32_t update_color_buffer(
        uint32_t color_buffer,
        uint32_t x,
        uint32_t y,
        uint32_t width,
        uint32_t height,
        uint32_t format,
        uint32_t type,
        const void* pixels,
        uint32_t bytes);

    [[nodiscard]] int32_t read_color_buffer(
        uint32_t color_buffer,
        uint32_t x,
        uint32_t y,
        uint32_t width,
        uint32_t height,
        uint32_t format,
        uint32_t type,
        void* pixels,
        uint32_t bytes);

    [[nodiscard]] int32_t post_color_buffer(uint32_t color_buffer);

    // Cross-backend zero-CPU-readback (GPU-to-GPU shared-texture copy) Vulkan -> ColorBuffer bridge.
    [[nodiscard]] bool get_color_buffer_dimensions(
        uint32_t color_buffer,
        uint32_t& out_w,
        uint32_t& out_h) const noexcept;
    [[nodiscard]] uint64_t mark_color_buffer_vk_copy_pending(uint32_t color_buffer) noexcept;
    void complete_color_buffer_vk_copy(
        uint32_t color_buffer,
        uint64_t ticket,
        bool copy_ok) noexcept;
    [[nodiscard]] VkCopyState color_buffer_vk_copy_state(uint32_t color_buffer) const noexcept;
    void count_dropped_vk_frame_once(uint32_t color_buffer) const noexcept;
    [[nodiscard]] bool consume_color_buffer_vk_copy_ok(uint32_t color_buffer) const noexcept;
    [[nodiscard]] uint64_t dropped_vk_frames_count() const noexcept {
        return dropped_vk_frames_count_.load(std::memory_order_acquire);
    }
    [[nodiscard]] uint64_t vk_copy_abandoned_count() const noexcept {
        return vk_copy_abandoned_count_.load(std::memory_order_acquire);
    }
    [[nodiscard]] uint64_t vk_copy_device_removed_count() const noexcept {
        return vk_copy_device_removed_count_.load(std::memory_order_acquire);
    }
    [[nodiscard]] static VkCopyAcquireStatus classify_keyed_mutex_acquire(
        HRESULT acquire_hr,
        HRESULT device_removed_reason) noexcept;
    // VULKAN SESSION THREADS ONLY (never call from compositor, SurfaceFlinger, RenderThread, or
    // any consumer path — consumers must query color_buffer_vk_copy_state() and never wait).
    [[nodiscard]] bool wait_color_buffer_vk_copy(
        uint32_t color_buffer,
        uint32_t timeout_ms = 2000u) noexcept;
    [[nodiscard]] bool copy_vulkan_shared_to_color_buffer(
        uint32_t color_buffer,
        ID3D11Texture2D* shared_tex,
        IDXGIKeyedMutex* keyed_mutex,
        uint64_t ticket) noexcept;

    // Cross-device zero-CPU-readback GPU-to-GPU hardware video decode/encode ColorBuffer bridge.
    // All transfers enforce constant-time ColorBufferToken authorization.
    [[nodiscard]] bool get_adapter_luid(LUID& out_luid) const noexcept override;
    [[nodiscard]] ColorBufferAuthResult copy_video_shared_to_color_buffer(
        uint32_t color_buffer,
        const ColorBufferToken& token,
        HANDLE shared_nt_handle,
        uint32_t src_w,
        uint32_t src_h) noexcept override;
    [[nodiscard]] ColorBufferAuthResult copy_color_buffer_to_video_shared(
        uint32_t color_buffer,
        const ColorBufferToken& token,
        HANDLE dst_shared_nt_handle,
        uint32_t& out_w,
        uint32_t& out_h) noexcept override;
    void evict_video_shared_handle(HANDLE shared_nt_handle) noexcept override;
    [[nodiscard]] size_t cached_video_shared_handle_count() const noexcept;

    [[nodiscard]] uint32_t create_image_from_color_buffer(
        uint32_t color_buffer,
        qiv::devices::GuestPrincipal caller = {});
    [[nodiscard]] uint32_t create_image_from_texture_2d(
        uint32_t context_id,
        uint32_t texture_id,
        int32_t level,
        qiv::devices::GuestPrincipal caller = {});
    [[nodiscard]] int32_t destroy_image(uint32_t image_id);
    [[nodiscard]] QivEglImageKHR resolve_egl_image(uint32_t image_id) const;
    // Non-blocking resolve for callers holding angle_mutex_; sets out_pending_color_buffer
    // when an async Vulkan copy is still in flight so the caller can drop angle_mutex_ to wait.
    [[nodiscard]] QivEglImageKHR try_resolve_egl_image(
        uint32_t image_id,
        uint32_t& out_pending_color_buffer) const noexcept;

    [[nodiscard]] uint64_t create_sync();
    [[nodiscard]] int32_t client_wait_sync(uint64_t sync_id, uint64_t timeout_ns);
    void destroy_sync(uint64_t sync_id);

    [[nodiscard]] uint32_t create_window_surface(
        uint32_t config_id,
        uint32_t width,
        uint32_t height,
        qiv::devices::GuestPrincipal caller = {});
    void destroy_window_surface(uint32_t surface_id);
    [[nodiscard]] int32_t set_window_color_buffer(
        uint32_t surface_id,
        uint32_t color_buffer,
        uint32_t bound_ctx = 0u,
        uint32_t bound_draw_surf = 0u,
        uint32_t bound_read_surf = 0u);

    [[nodiscard]] uint32_t create_context(
        uint32_t config_id,
        uint32_t share_ctx_id,
        uint32_t gl_version,
        qiv::devices::GuestPrincipal caller = {});
    void destroy_context(uint32_t context_id);
    [[nodiscard]] uint32_t context_gl_major(uint32_t context_id) const noexcept;

    [[nodiscard]] int32_t make_current(
        uint32_t context_id,
        uint32_t draw_surface_id,
        uint32_t read_surface_id,
        uint32_t& out_bound_ctx,
        uint32_t& out_bound_surf,
        uint32_t* out_bound_read_surf = nullptr);
    void rebind_current_locked(uint32_t context_id, uint32_t draw_surface_id, uint32_t read_surface_id) noexcept;
    void unbind_current_locked() noexcept;

    [[nodiscard]] int32_t flush_window_color_buffer(
        uint32_t surface_id,
        uint32_t current_context_id);

    void release_thread() noexcept;

private:
    struct AngleVulkanState;

    struct BufferSlot {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> angle_texture;
        Microsoft::WRL::ComPtr<IDXGIKeyedMutex> angle_mutex;
        bool angle_acquired = false;
        Microsoft::WRL::ComPtr<ID3D11Texture2D> ui_texture;
        Microsoft::WRL::ComPtr<IDXGIKeyedMutex> ui_mutex;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> ui_srv;
        QivEglSurface egl_surface = nullptr;
        uint64_t vk_image = 0ULL;
        uint64_t vk_memory = 0ULL;
        bool vk_layout_initialized = false;
    };

    // Refcounted VRAM ColorBuffer shared across guest processes (App -> SurfaceFlinger -> HWC3).
    // Lives purely on angle_device_ (D3D11 mode) or ANGLE's VkDevice (Vulkan mode) with zero
    // intra-device KeyedMutex conflicts across EGLImage readers; always stores Android top-down
    // pixel order; published zero-copy GPU-to-GPU via triple-buffered post_slots_.
    struct ColorBufferObj {
        uint32_t width = 0;
        uint32_t height = 0;
        uint32_t internal_format = 0;
        uint32_t ref_count = 1;
        bool pending_adopt = false;
        uint64_t creator_group_id = 0ULL;
        uint32_t charged_uid = 0u;
        uint64_t estimated_bytes = 0ULL;
        ColorBufferToken token{};
        std::chrono::steady_clock::time_point created_at{};
        std::chrono::steady_clock::time_point zero_ref_at{};
        uint64_t vk_copy_ticket_pending = 0ULL;
        uint64_t vk_copy_ticket_done = 0ULL;
        mutable uint64_t vk_copy_ticket_counted_drop = 0ULL;
        bool vk_copy_last_ok = true;
        Microsoft::WRL::ComPtr<ID3D11Texture2D> angle_texture;
        uint64_t vk_image = 0ULL;
        uint64_t vk_memory = 0ULL;
        QivEglImageKHR egl_image = nullptr;
    };

    struct ContextObj {
        QivEglContext egl_ctx = nullptr;
        uint32_t gl_major = 3u;
        uint32_t charged_uid = 0u;
        bool compiler_threads_configured = false;
    };

    struct ImageObj {
        uint32_t color_buffer_id = 0; // 0 for GL texture-backed EGLImages
        QivEglImageKHR egl_image = nullptr;
        bool owns_egl_image = false;
        uint32_t charged_uid = 0u;
    };

    struct SyncObj {
        QivEglSyncKHR egl_sync = nullptr;
    };

    struct WindowSurfaceObj {
        uint32_t width = 0;
        uint32_t height = 0;
        uint32_t config_id = 1u;
        uint32_t msaa_samples = 0u;
        uint32_t write_idx = 0;
        uint32_t attached_cb = 0;
        uint32_t attached_render_w = 0;
        uint32_t attached_render_h = 0;
        uint32_t charged_uid = 0u;
        Microsoft::WRL::ComPtr<ID3D11Texture2D> attached_render_tex;
        QivEglSurface attached_egl_surface = nullptr;
        QivEglImageKHR attached_egl_image = nullptr;
        uint64_t vk_unattached_image = 0ULL;
        uint64_t vk_unattached_memory = 0ULL;
        QivEglImageKHR vk_unattached_egl_image = nullptr;
        std::array<BufferSlot, kSwapSlotCount> slots{};
    };

    AngleBackend() = default;

    static constexpr size_t kMaxColorBuffers = 4096u;
    static constexpr size_t kMaxDormantColorBuffers = 64u;
    static constexpr auto kZeroRefGracePeriod = std::chrono::seconds(5);
    static constexpr size_t kMaxWindowSurfaces = 1024u;
    static constexpr size_t kMaxContexts = 512u;
    static constexpr size_t kMaxImages = 4096u;
    static constexpr size_t kMaxSyncs = 4096u;

    [[nodiscard]] uint32_t alloc_handle_locked() noexcept;
    [[nodiscard]] QivEglConfig resolve_host_egl_config(uint32_t config_id) const noexcept;
    [[nodiscard]] uint32_t msaa_samples_for_config(uint32_t config_id) const noexcept;
    [[nodiscard]] bool allocate_shared_slot(
        BufferSlot& slot,
        uint32_t width,
        uint32_t height,
        bool create_egl_surface,
        uint32_t config_id = 1u);
    void release_slot(BufferSlot& slot) noexcept;
    [[nodiscard]] bool allocate_surface_slots_locked(WindowSurfaceObj& surf, uint32_t width, uint32_t height);
    void release_surface_slots_locked(WindowSurfaceObj& surf) noexcept;
    void release_attached_render_surface_locked(WindowSurfaceObj& surf) noexcept;
    [[nodiscard]] bool ensure_color_buffer_egl_image_locked(ColorBufferObj& cb) noexcept;
    void release_color_buffer_locked(ColorBufferObj& cb) noexcept;
    void erase_color_buffer_locked(const std::unordered_map<uint32_t, ColorBufferObj>::iterator& it) noexcept;
    void close_color_buffer_locked(uint32_t color_buffer) noexcept;
    void reap_dormant_color_buffers_locked(bool force_all = false) noexcept;
    void reap_dormant_color_buffers_for_uid_locked(uint32_t uid) noexcept;
    void reap_dormant_color_buffers_for_apps_locked() noexcept;
    void reap_stale_unadopted_color_buffers_locked() noexcept;
    [[nodiscard]] QivEglSurface resolve_surface_egl_locked(const WindowSurfaceObj& surf) const noexcept;
    [[nodiscard]] bool blit_flip_y_egl_images(
        QivEglImageKHR src_image,
        QivEglImageKHR dst_image,
        uint32_t width,
        uint32_t height) noexcept;
    [[nodiscard]] bool blit_surface_to_egl_image(
        QivEglSurface src_surface,
        QivEglImageKHR dst_image,
        uint32_t width,
        uint32_t height,
        bool flip_y,
        bool is_msaa = false) noexcept;
    [[nodiscard]] bool color_buffer_has_backing(const ColorBufferObj& cb) const noexcept {
        return cb.angle_texture != nullptr || cb.vk_image != 0ULL;
    }
    [[nodiscard]] bool vk_create_color_buffer_image(
        uint32_t width,
        uint32_t height,
        uint64_t& out_image,
        uint64_t& out_memory) noexcept;
    [[nodiscard]] bool vk_import_d3d11_nt_handle(
        HANDLE nt_handle,
        uint32_t width,
        uint32_t height,
        uint64_t& out_image,
        uint64_t& out_memory) noexcept;
    static constexpr size_t kMaxRetiredVkImages = 8u;
    void vk_retire_image_and_memory(uint64_t image, uint64_t memory) noexcept;
    void vk_drain_retired_images(bool force_wait_idle) noexcept;
    void vk_maybe_drain_retired_images() noexcept;
    [[nodiscard]] bool vk_transfer_color_buffer_and_shared(
        QivEglImageKHR cb_egl_image,
        uint64_t cb_vk_image,
        uint64_t shared_vk_image,
        uint64_t shared_vk_memory,
        uint32_t copy_w,
        uint32_t copy_h,
        bool cb_to_shared,
        bool use_keyed_mutex,
        bool* shared_layout_initialized = nullptr) noexcept;
    [[nodiscard]] int32_t publish_color_buffer_vk(
        uint64_t cb_vk_image,
        QivEglImageKHR cb_egl_image,
        uint32_t width,
        uint32_t height);
    [[nodiscard]] int32_t publish_color_buffer_texture(ID3D11Texture2D* src_tex, uint32_t width, uint32_t height);
    [[nodiscard]] bool wait_color_buffer_vk_copy_impl(
        uint32_t color_buffer,
        uint32_t timeout_ms) const noexcept;

    Microsoft::WRL::ComPtr<ID3D11Device1> ui_device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> ui_context_;
    Microsoft::WRL::ComPtr<ID3D11Device> angle_device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> angle_context_;
    Microsoft::WRL::ComPtr<ID3D11Device> compute_device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> compute_context_;
    std::unique_ptr<TextureTranscoder> transcoder_;
    std::shared_ptr<IBlobCacheStore> shader_cache_;
    std::mutex transcoder_mutex_;
    bool supports_bc1_ = false;
    bool supports_bc3_ = false;
    bool supports_s3tc_srgb_ = false;
    bool supports_bc7_ = false;
    FramePresenter* presenter_ = nullptr;

    HMODULE egl_module_ = nullptr;
    HMODULE gles_module_ = nullptr;
    AngleProcs procs_{};

    QivEglDeviceEXT egl_device_ = nullptr;
    QivEglDisplay display_ = nullptr;
    QivEglConfig default_config_ = nullptr;
    QivEglConfig msaa2_config_ = nullptr;
    QivEglConfig msaa4_config_ = nullptr;
    bool supports_no_config_context_ = false;
    QivEglContext blit_ctx_ = nullptr;
    QivEglSurface blit_surface_ = nullptr;
    GLuint blit_src_fbo_ = 0u;
    GLuint blit_dst_fbo_ = 0u;
    GLuint blit_src_tex_ = 0u;
    GLuint blit_dst_tex_ = 0u;
    GLuint blit_resolve_tex_ = 0u;
    uint32_t blit_resolve_w_ = 0u;
    uint32_t blit_resolve_h_ = 0u;
    int32_t egl_major_ = 0;
    int32_t egl_minor_ = 0;
    uint32_t backed_gles_version_ = 0x30000u;
    bool angle_vulkan_active_ = false;
    bool parallel_shader_compile_active_ = false;
    std::unique_ptr<AngleVulkanState> vk_state_;
    std::string gl_renderer_;
    std::string gl_version_;

    std::recursive_mutex angle_mutex_;
    mutable std::mutex obj_mutex_;
    mutable std::condition_variable vk_copy_cv_;
    bool shutting_down_ = false;
    uint32_t next_handle_ = 1u;
    uint64_t next_sync_handle_ = 1ULL;
    std::unordered_map<uint32_t, ColorBufferObj> color_buffers_;
    std::unordered_map<uint32_t, WindowSurfaceObj> window_surfaces_;
    std::unordered_map<uint32_t, ContextObj> contexts_;
    std::unordered_map<uint32_t, ImageObj> images_;
    std::unordered_map<uint64_t, SyncObj> syncs_;
    AngleResourceQuota quota_{};
    TokenRngFn token_rng_ = &mint_color_buffer_token;
    AngleVkCopyTestHooks vk_copy_test_hooks_{};

    // Process-scoped handle ownership groups (guarded by angle_mutex_).
    uint64_t next_synthetic_group_id_ = 1ULL;
    std::unordered_map<uint64_t, std::shared_ptr<ProcessResourceGroup>> process_groups_;

    // Strong refcounted wrapper for imported Vulkan external-memory video surfaces so concurrent
    // evict_video_shared_handle() / LRU replacement can never free VkImage/VkDeviceMemory mid-transfer.
    struct VkImportedSurface {
        AngleBackend* owner = nullptr;
        uint64_t vk_image = 0ULL;
        uint64_t vk_memory = 0ULL;
        bool vk_layout_initialized = false;
        std::atomic<bool> drain_on_destroy{false};

        VkImportedSurface(AngleBackend* o, uint64_t img, uint64_t mem) noexcept
            : owner(o), vk_image(img), vk_memory(mem) {}
        ~VkImportedSurface() noexcept;
        VkImportedSurface(const VkImportedSurface&) = delete;
        VkImportedSurface& operator=(const VkImportedSurface&) = delete;
    };

    struct VideoSharedCacheEntry {
        HANDLE handle = nullptr;
        Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
        Microsoft::WRL::ComPtr<IDXGIKeyedMutex> keyed_mutex;
        std::shared_ptr<VkImportedSurface> vk_surface;
        uint32_t width = 0u;
        uint32_t height = 0u;
        uint64_t last_use = 0ULL;
    };
    static constexpr size_t kMaxCachedVideoSharedHandles = 32u;

    [[nodiscard]] bool resolve_video_shared_surface_locked(
        HANDLE shared_nt_handle,
        Microsoft::WRL::ComPtr<ID3D11Texture2D>& out_tex,
        Microsoft::WRL::ComPtr<IDXGIKeyedMutex>& out_km,
        uint32_t& out_w,
        uint32_t& out_h,
        std::shared_ptr<VkImportedSurface>* out_vk_surface = nullptr) noexcept;

    // Dedicated triple-buffered shared VRAM presentation ring for rcPostColorBuffer / attached ColorBuffers.
    mutable std::mutex video_shared_cache_mutex_;
    std::array<VideoSharedCacheEntry, kMaxCachedVideoSharedHandles> video_shared_cache_{};
    uint64_t video_shared_cache_tick_ = 0ULL;

    std::mutex post_mutex_;
    uint32_t post_width_ = 0u;
    uint32_t post_height_ = 0u;
    uint32_t post_idx_ = 0u;
    std::array<BufferSlot, kSwapSlotCount> post_slots_{};
    std::atomic<bool> post_cb_mode_{false};

    std::atomic<uint64_t> frame_seq_{0};
    std::atomic<uint64_t> cpu_readback_count_{0};
    std::atomic<uint64_t> sw_lock_readback_count_{0};
    mutable std::atomic<uint64_t> dropped_vk_frames_count_{0};
    std::atomic<uint64_t> vk_copy_abandoned_count_{0};
    std::atomic<uint64_t> vk_copy_device_removed_count_{0};
    mutable std::atomic<uint64_t> cb_auth_denials_{0};
    std::atomic<uint64_t> cb_unheld_denials_{0};
    std::atomic<uint64_t> session_token_kills_{0};
    std::atomic<uint64_t> vk_images_destroyed_count_{0};
    std::atomic<uint64_t> vk_xfer_skipped_in_flight_{0};
    std::atomic<bool> allow_post_fallback_es3_downgrade_{false};
};

} // namespace qiv::gfx

// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include "devices/qiv_asg.hpp"
#include "gfx/angle_api.hpp"

#include <Windows.h>
#include <d3d11_1.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>

namespace qiv::gfx {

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
    void publish(PublishedFrame frame) noexcept;
    [[nodiscard]] PublishedFrame latest() const noexcept;
    [[nodiscard]] uint64_t presented_frame_count() const noexcept {
        return frame_count_.load(std::memory_order_acquire);
    }

private:
    mutable std::mutex mutex_;
    PublishedFrame latest_{};
    std::atomic<uint64_t> frame_count_{0};
};

// Zero-copy ANGLE D3D11 backend bound directly to QivPlayer's ID3D11Device via
// eglCreateDeviceANGLE(EGL_D3D11_DEVICE_ANGLE) and EGL_D3D_TEXTURE_ANGLE (0x33A3).
class AngleBackend {
public:
    static constexpr size_t kSwapSlotCount = 3u;

    ~AngleBackend();

    AngleBackend(const AngleBackend&) = delete;
    AngleBackend& operator=(const AngleBackend&) = delete;
    AngleBackend(AngleBackend&&) = delete;
    AngleBackend& operator=(AngleBackend&&) = delete;

    [[nodiscard]] static std::expected<std::unique_ptr<AngleBackend>, std::string> create(
        ID3D11Device* d3d11_device,
        FramePresenter* presenter,
        const std::filesystem::path& angle_dir_override = {});

    [[nodiscard]] qiv::devices::RenderSessionFactory create_session_factory();

    [[nodiscard]] const AngleProcs& procs() const noexcept { return procs_; }
    [[nodiscard]] QivEglDisplay display() const noexcept { return display_; }
    [[nodiscard]] const std::string& gl_renderer_string() const noexcept { return gl_renderer_; }
    [[nodiscard]] const std::string& gl_version_string() const noexcept { return gl_version_; }
    [[nodiscard]] uint64_t cpu_readback_count() const noexcept { return 0u; }

    // renderControl / EGL host object operations (thread-safe across RenderThreads)
    [[nodiscard]] int32_t egl_initialize(int32_t* major, int32_t* minor) const noexcept;
    [[nodiscard]] int32_t egl_choose_config(uint32_t* configs, uint32_t max_configs) const noexcept;
    [[nodiscard]] int32_t egl_get_config_attrib(uint32_t config_id, int32_t attrib, int32_t* value) const noexcept;

    [[nodiscard]] uint32_t create_color_buffer(uint32_t width, uint32_t height, uint32_t internal_format);
    void destroy_color_buffer(uint32_t color_buffer);

    [[nodiscard]] uint32_t create_window_surface(uint32_t config_id, uint32_t width, uint32_t height);
    void destroy_window_surface(uint32_t surface_id);
    [[nodiscard]] int32_t set_window_color_buffer(
        uint32_t surface_id,
        uint32_t color_buffer,
        uint32_t bound_ctx = 0u,
        uint32_t bound_draw_surf = 0u,
        uint32_t bound_read_surf = 0u);

    [[nodiscard]] uint32_t create_context(uint32_t config_id, uint32_t share_ctx_id, uint32_t gl_version);
    void destroy_context(uint32_t context_id);

    [[nodiscard]] int32_t make_current(
        uint32_t context_id,
        uint32_t draw_surface_id,
        uint32_t read_surface_id,
        uint32_t& out_bound_ctx,
        uint32_t& out_bound_surf,
        uint32_t* out_bound_read_surf = nullptr);

    [[nodiscard]] int32_t flush_window_color_buffer(
        uint32_t surface_id,
        uint32_t current_context_id);

    void release_thread() noexcept;

private:
    struct BufferSlot {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> angle_texture;
        Microsoft::WRL::ComPtr<IDXGIKeyedMutex> angle_mutex;
        bool angle_acquired = false;
        Microsoft::WRL::ComPtr<ID3D11Texture2D> ui_texture;
        Microsoft::WRL::ComPtr<IDXGIKeyedMutex> ui_mutex;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> ui_srv;
        QivEglSurface egl_surface = nullptr;
    };

    struct ColorBufferObj {
        uint32_t width = 0;
        uint32_t height = 0;
        uint32_t internal_format = 0;
    };

    struct WindowSurfaceObj {
        uint32_t width = 0;
        uint32_t height = 0;
        uint32_t write_idx = 0;
        uint32_t attached_cb = 0;
        std::array<BufferSlot, kSwapSlotCount> slots{};
    };

    AngleBackend() = default;

    static constexpr size_t kMaxColorBuffers = 4096u;
    static constexpr size_t kMaxWindowSurfaces = 1024u;
    static constexpr size_t kMaxContexts = 512u;

    [[nodiscard]] uint32_t alloc_handle_locked() noexcept;
    [[nodiscard]] bool allocate_surface_slots_locked(WindowSurfaceObj& surf, uint32_t width, uint32_t height);
    void release_surface_slots_locked(WindowSurfaceObj& surf) noexcept;

    Microsoft::WRL::ComPtr<ID3D11Device1> ui_device_;
    Microsoft::WRL::ComPtr<ID3D11Device> angle_device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> angle_context_;
    FramePresenter* presenter_ = nullptr;

    HMODULE egl_module_ = nullptr;
    HMODULE gles_module_ = nullptr;
    AngleProcs procs_{};

    QivEglDeviceEXT egl_device_ = nullptr;
    QivEglDisplay display_ = nullptr;
    QivEglConfig default_config_ = nullptr;
    int32_t egl_major_ = 0;
    int32_t egl_minor_ = 0;
    std::string gl_renderer_;
    std::string gl_version_;

    mutable std::mutex obj_mutex_;
    uint32_t next_handle_ = 1u;
    std::unordered_map<uint32_t, ColorBufferObj> color_buffers_;
    std::unordered_map<uint32_t, WindowSurfaceObj> window_surfaces_;
    std::unordered_map<uint32_t, QivEglContext> contexts_;
    std::atomic<uint64_t> frame_seq_{0};
};

} // namespace qiv::gfx

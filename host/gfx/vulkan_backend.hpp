// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include "devices/qiv_asg.hpp"
#include "gfx/angle_backend.hpp"
#include "gfx/gfx_backend_choice.hpp"
#include "gfx/texture_transcoder.hpp"
#include "gfx/vulkan_sync_thread.hpp"
#include <qiv/gfx/vk_wire_codec.hpp>

#include <Windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

namespace qiv::gfx {

class VulkanAsgSession;
class VulkanWireDecoder;

[[nodiscard]] constexpr uint32_t effective_vulkan_api_version(
    uint32_t phys_api,
    uint32_t target_api) noexcept {
    return (phys_api < target_api) ? phys_api : target_api;
}

// Switchable Native Vulkan 1.3 host backend (dynamically loads vulkan-1.dll with zero
// compile-time Vulkan SDK link dependency on CI). Matches the DXGI AdapterLuid, imports
// shared DXGI NT-handle textures via VK_KHR_external_memory_win32 + VK_KHR_win32_keyed_mutex
// strictly from VK_IMAGE_LAYOUT_GENERAL, and completes GPU fences asynchronously on
// VulkanSyncThread (zero vkQueueWaitIdle, zero CPU readback).
class VulkanBackend {
public:
    static constexpr uint32_t kMaxSharedColorBuffers = 2048u;
    static constexpr uint32_t kMaxDimension = 8192u;
    static constexpr uint32_t kAsgFlagVulkanStream = 1u;

    ~VulkanBackend();

    VulkanBackend(const VulkanBackend&) = delete;
    VulkanBackend& operator=(const VulkanBackend&) = delete;
    VulkanBackend(VulkanBackend&&) = delete;
    VulkanBackend& operator=(VulkanBackend&&) = delete;

    using SyncIrqCallback = std::function<void(uint64_t)>;

    [[nodiscard]] static std::expected<std::unique_ptr<VulkanBackend>, std::string> create(
        ID3D11Device* ui_device,
        LUID adapter_luid,
        FramePresenter* presenter,
        qiv::devices::QivAsgDevice* asg_device = nullptr,
        const std::filesystem::path& shader_cache_dir = {},
        uint64_t shader_cache_max_bytes = 64ULL * 1024ULL * 1024ULL,
        std::shared_ptr<IBlobCacheStore> external_blob_cache = {});

    // Multiplexes native Vulkan ASG sessions (VkDecoder) alongside ANGLE GLES 3.0 sessions.
    [[nodiscard]] qiv::devices::RenderSessionFactory create_session_factory(
        AngleBackend* angle_fallback);

    // Allocates a zero-copy DXGI <-> Vulkan shared RGBA8 ColorBuffer.
    [[nodiscard]] std::expected<uint32_t, std::string> create_shared_color_buffer(
        uint32_t width,
        uint32_t height);
    void destroy_shared_color_buffer(uint32_t color_buffer_id) noexcept;

    // Submits a real Vulkan render pass clearing top/bottom halves of a shared ColorBuffer
    // strictly from VK_IMAGE_LAYOUT_GENERAL, synchronizes via VkWin32KeyedMutex + SyncThread
    // fence (zero vkQueueWaitIdle), and publishes zero-copy to FramePresenter on completion.
    [[nodiscard]] std::expected<uint64_t, std::string> submit_split_clear_and_present(
        uint32_t color_buffer_id,
        const float top_rgba[4],
        const float bottom_rgba[4],
        uint64_t sync_id = 0ULL);

    // Decodes a single validated Vulkan wire packet received over an ASG stream.
    [[nodiscard]] bool process_vk_wire_packet(
        const uint8_t* data,
        size_t len,
        uint64_t& out_serial);

    [[nodiscard]] const QivVkHostCapsPayload& host_caps() const noexcept;
    [[nodiscard]] std::unique_ptr<VulkanWireDecoder> create_wire_decoder(
        AngleBackend* angle_backend = nullptr,
        qiv::devices::GuestPrincipal principal = {});
    [[nodiscard]] bool save_pipeline_cache() noexcept;

    [[nodiscard]] bool wait_for_completed_serial(uint64_t serial, uint32_t timeout_ms) const noexcept;
    [[nodiscard]] uint64_t completed_serial() const noexcept;
    [[nodiscard]] uint64_t cpu_readback_count() const noexcept {
        return cpu_readback_count_.load(std::memory_order_acquire);
    }
    [[nodiscard]] size_t active_color_buffer_count() const noexcept;
    [[nodiscard]] uint32_t live_vk_handle_count() const noexcept {
        return live_vk_handles_.load(std::memory_order_acquire);
    }
    [[nodiscard]] uint64_t vk_submissions_count() const noexcept {
        return vk_submissions_count_.load(std::memory_order_acquire);
    }
    [[nodiscard]] uint64_t async_pipeline_compiles_count() const noexcept {
        return async_pipeline_compiles_.load(std::memory_order_acquire);
    }
    void set_periodic_cache_save_policy_for_testing(
        uint64_t pipeline_threshold,
        uint32_t min_interval_ms) noexcept;
    [[nodiscard]] uint32_t vk_active_sessions_count() const noexcept {
        return vk_active_sessions_count_.load(std::memory_order_acquire);
    }
    [[nodiscard]] uint32_t active_app_uid_device_count() const noexcept;
    [[nodiscard]] uint64_t uid_vram_bytes(uint32_t uid) const noexcept;
    [[nodiscard]] uint64_t transcoded_texture_count() const noexcept {
        return transcoder_ ? transcoder_->transcoded_count() : 0ULL;
    }
    [[nodiscard]] uint64_t transcoded_vram_saved_bytes() const noexcept {
        return transcoder_ ? transcoder_->vram_saved_bytes() : 0ULL;
    }
    [[nodiscard]] bool pipeline_cache_loaded() const noexcept {
        return pipeline_cache_loaded_.load(std::memory_order_acquire);
    }
    [[nodiscard]] uint64_t pipeline_cache_bytes() const noexcept {
        return pipeline_cache_bytes_.load(std::memory_order_acquire);
    }
    [[nodiscard]] uint64_t validation_error_count() const noexcept {
        return validation_error_count_.load(std::memory_order_acquire);
    }
    [[nodiscard]] uint64_t protocol_violation_count() const noexcept {
        return protocol_violation_count_.load(std::memory_order_acquire);
    }
    [[nodiscard]] const std::string& device_name() const noexcept { return device_name_; }
    [[nodiscard]] uint32_t api_version() const noexcept { return api_version_; }
    [[nodiscard]] std::string renderer_label() const;

    void set_asg_device(qiv::devices::QivAsgDevice* asg_device) noexcept;
    void set_sync_irq_callback(SyncIrqCallback cb);
    void shutdown() noexcept;

private:
    friend class VulkanAsgSession;
    struct Impl;
    VulkanBackend();

    std::unique_ptr<Impl> impl_;
    Microsoft::WRL::ComPtr<ID3D11Device> ui_device_;
    Microsoft::WRL::ComPtr<ID3D11Device> compute_device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> compute_context_;
    std::unique_ptr<TextureTranscoder> transcoder_;
    FramePresenter* presenter_ = nullptr;
    std::atomic<qiv::devices::QivAsgDevice*> asg_device_{nullptr};
    mutable std::mutex sync_irq_cb_mutex_;
    SyncIrqCallback sync_irq_cb_;

    std::string device_name_;
    uint32_t api_version_ = 0u;
    std::atomic<uint64_t> next_serial_{1ULL};
    std::atomic<uint64_t> frame_seq_{0ULL};
    std::atomic<uint64_t> cpu_readback_count_{0ULL};
    std::atomic<uint64_t> vk_submissions_count_{0ULL};
    std::atomic<uint64_t> async_pipeline_compiles_{0ULL};
    std::atomic<uint32_t> vk_active_sessions_count_{0u};
    std::atomic<uint32_t> live_vk_handles_{0u};
    std::atomic<bool> pipeline_cache_loaded_{false};
    std::atomic<uint64_t> pipeline_cache_bytes_{0ULL};
    std::atomic<uint64_t> validation_error_count_{0ULL};
    std::atomic<uint64_t> protocol_violation_count_{0ULL};
};

} // namespace qiv::gfx

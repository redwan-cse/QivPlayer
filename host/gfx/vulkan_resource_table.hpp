// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#ifndef VK_USE_PLATFORM_WIN32_KHR
#define VK_USE_PLATFORM_WIN32_KHR
#endif
#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include <vulkan/vulkan.h>

#include <qiv/gfx/vk_wire_codec.hpp>
#include "vk_qiv_dispatch.hpp"

#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace qiv::gfx {

class AngleBackend;
class TextureTranscoder;
class VulkanResourceTable;
class VulkanSyncThread;

// Tracks all live per-session VulkanResourceTable instances for a VulkanBackend so that
// VulkanBackend::shutdown() drains and destroys active session handles prior to vkDestroyDevice,
// while abrupt session teardown can safely destroy handles independently.
struct VulkanSessionRegistry {
    std::mutex mutex;
    std::condition_variable cv;
    bool device_alive = true;
    uint32_t pending_cleanups = 0u;
    std::vector<VulkanResourceTable*> active_tables;

    [[nodiscard]] bool register_table(VulkanResourceTable* table) noexcept;
    // Removes `table` from `active_tables` and increments `pending_cleanups` when found.
    [[nodiscard]] bool begin_unregister(VulkanResourceTable* table) noexcept;
    void finish_unregister() noexcept;
    void destroy_all_active_tables() noexcept;
};

struct VulkanHostServices {
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice physical_device = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t graphics_queue_family = 0u;
    VkPipelineCache pipeline_cache = VK_NULL_HANDLE;
    const QivVkDispatchTable* vk = nullptr;
    VkPhysicalDeviceMemoryProperties memory_properties{};
    uint32_t device_local_type_index = UINT32_MAX;
    uint32_t host_coherent_type_index = UINT32_MAX;
    uint32_t device_local_type_mask = 0u;
    uint32_t host_coherent_type_mask = 0u;
    uint64_t non_coherent_atom_size = 64ULL;
    bool host_native_etc2 = false;
    bool host_native_astc_ldr = false;
    bool timeline_semaphore_enabled = false;
    bool dynamic_rendering_enabled = false;
    bool imageless_framebuffer_enabled = false;
    bool inline_uniform_block_enabled = false;
    bool extended_dynamic_state_enabled = false;
    bool extended_dynamic_state2_enabled = false;
    ID3D11Device* ui_device = nullptr;
    TextureTranscoder* transcoder = nullptr;
    AngleBackend* angle_backend = nullptr;
    VulkanSyncThread* sync_thread = nullptr;
    std::mutex* queue_mutex = nullptr;
    std::atomic<uint32_t>* live_vk_handles = nullptr;
    QivVkHostCapsPayload host_caps{};
    std::shared_ptr<VulkanSessionRegistry> session_registry;
};

struct TranscodedImageInfo {
    uint32_t guest_vk_format = 0u;
    uint32_t host_vk_format = 0u;
    uint32_t width = 0u;
    uint32_t height = 0u;
    uint32_t depth = 1u;
    uint32_t mip_levels = 1u;
    uint32_t array_layers = 1u;
};

struct SwapchainBindingInfo {
    uint32_t angle_cb_id = 0u;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> d3d_texture;
    Microsoft::WRL::ComPtr<IDXGIKeyedMutex> keyed_mutex;
    VkImage vk_image = VK_NULL_HANDLE;
    VkDeviceMemory vk_memory = VK_NULL_HANDLE;
    uint32_t width = 0u;
    uint32_t height = 0u;
    uint32_t guest_vk_format = 0u;
    uint32_t host_vk_format = 0u;
    uint64_t pending_copy_ticket = 0ULL;
};

// Per-session opaque uint64_t -> host Vk* handle maps with bounded capacity and
// strict reverse-dependency teardown (SIGKILL-safe).
class VulkanResourceTable {
public:
    static constexpr uint32_t kMaxPerTypeHandles = 4096u;
    static constexpr uint64_t kMaxMappedMemoryBytes = 512ULL * 1024ULL * 1024ULL;
    static constexpr uint64_t kMaxTotalSessionMemoryBytes = 2048ULL * 1024ULL * 1024ULL;

    struct BufferEntry {
        VkBuffer handle = VK_NULL_HANDLE;
        uint64_t size = 0ULL;
        uint32_t usage = 0u;
        uint32_t host_memory_type_bits = 0u;
    };

    struct BufferViewEntry {
        VkBufferView handle = VK_NULL_HANDLE;
        uint64_t buffer_id = 0ULL;
    };

    struct ImageEntry {
        VkImage handle = VK_NULL_HANDLE;
        uint32_t width = 0u;
        uint32_t height = 0u;
        uint32_t depth = 1u;
        uint32_t mip_levels = 1u;
        uint32_t array_layers = 1u;
        uint32_t guest_format = 0u;
        uint32_t host_format = 0u;
        uint32_t host_memory_type_bits = 0u;
        bool is_swapchain_image = false;
        bool is_transcoded = false;
    };

    struct ImageViewEntry {
        VkImageView handle = VK_NULL_HANDLE;
        uint64_t image_id = 0ULL;
    };

    struct SamplerEntry {
        VkSampler handle = VK_NULL_HANDLE;
    };

    struct MemoryEntry {
        VkDeviceMemory handle = VK_NULL_HANDLE;
        uint64_t allocation_size = 0ULL;
        uint32_t guest_memory_type_index = 0u;
        uint32_t host_memory_type_index = 0u;
        bool host_visible = false;
        bool host_coherent = false;
        void* mapped_ptr = nullptr;
        uint32_t bind_count = 0u;
    };

    struct ShaderModuleEntry {
        VkShaderModule handle = VK_NULL_HANDLE;
    };

    struct DescriptorSetLayoutEntry {
        VkDescriptorSetLayout handle = VK_NULL_HANDLE;
    };

    struct PipelineLayoutEntry {
        VkPipelineLayout handle = VK_NULL_HANDLE;
    };

    struct DescriptorPoolEntry {
        VkDescriptorPool handle = VK_NULL_HANDLE;
        bool allow_free_sets = false;
    };

    struct DescriptorSetEntry {
        VkDescriptorSet handle = VK_NULL_HANDLE;
        uint64_t pool_id = 0ULL;
    };

    struct TemplateBindingSlot {
        uint32_t dst_binding = 0u;
        uint32_t dst_array_element = 0u;
        uint32_t descriptor_count = 0u;
        uint32_t descriptor_type = 0u;
        size_t host_offset = 0u;
        size_t host_stride = 0u;
    };

    struct DescriptorUpdateTemplateEntry {
        VkDescriptorUpdateTemplate handle = VK_NULL_HANDLE;
        std::vector<TemplateBindingSlot> slots;
        size_t packed_buffer_bytes = 0u;
    };

    struct RenderPassEntry {
        VkRenderPass handle = VK_NULL_HANDLE;
    };

    struct FramebufferEntry {
        VkFramebuffer handle = VK_NULL_HANDLE;
    };

    struct PipelineEntry {
        VkPipeline handle = VK_NULL_HANDLE;
        uint32_t bind_point = 0u;
        bool allows_derivatives = false;
    };

    struct CommandPoolEntry {
        VkCommandPool handle = VK_NULL_HANDLE;
        uint32_t flags = 0u;
    };

    struct CommandBufferEntry {
        VkCommandBuffer handle = VK_NULL_HANDLE;
        uint64_t pool_id = 0ULL;
        uint32_t level = 0u;
    };

    struct FenceEntry {
        VkFence handle = VK_NULL_HANDLE;
    };

    struct SemaphoreEntry {
        VkSemaphore handle = VK_NULL_HANDLE;
        bool is_timeline = false;
    };

    struct EventEntry {
        VkEvent handle = VK_NULL_HANDLE;
    };

    struct QueryPoolEntry {
        VkQueryPool handle = VK_NULL_HANDLE;
        uint32_t query_type = 0u;
        uint32_t query_count = 0u;
    };

    explicit VulkanResourceTable(VulkanHostServices services);
    ~VulkanResourceTable();

    VulkanResourceTable(const VulkanResourceTable&) = delete;
    VulkanResourceTable& operator=(const VulkanResourceTable&) = delete;
    VulkanResourceTable(VulkanResourceTable&&) = delete;
    VulkanResourceTable& operator=(VulkanResourceTable&&) = delete;

    void request_abort() noexcept {
        abort_requested_.store(true, std::memory_order_release);
    }
    [[nodiscard]] bool abort_requested() const noexcept {
        return abort_requested_.load(std::memory_order_acquire);
    }

    [[nodiscard]] bool is_registered() const noexcept {
        return registered_with_registry_;
    }

    // Destroys all live host Vulkan handles owned by this session in strict reverse
    // dependency order and releases any pending swapchain ColorBuffer copy tickets.
    void destroy_all() noexcept;

    void track_live_handle(int32_t delta) noexcept;
    [[nodiscard]] uint32_t session_live_handles() const noexcept {
        return session_live_handles_.load(std::memory_order_acquire);
    }

    [[nodiscard]] const VulkanHostServices& services() const noexcept { return services_; }
    [[nodiscard]] std::mutex& mutex() noexcept { return mutex_; }
    [[nodiscard]] uint64_t host_visible_memory_bytes() const noexcept { return host_visible_memory_bytes_; }
    [[nodiscard]] uint64_t total_memory_bytes() const noexcept { return total_memory_bytes_; }

    [[nodiscard]] uint64_t alloc_id() noexcept {
        uint64_t id = next_handle_id_++;
        if (id == 0ULL) {
            id = next_handle_id_++;
        }
        return id;
    }

    // Capacity checks (caller holds mutex())
    [[nodiscard]] bool can_allocate_buffer(size_t count = 1u) const noexcept;
    [[nodiscard]] bool can_allocate_buffer_view(size_t count = 1u) const noexcept;
    [[nodiscard]] bool can_allocate_image(size_t count = 1u) const noexcept;
    [[nodiscard]] bool can_allocate_image_view(size_t count = 1u) const noexcept;
    [[nodiscard]] bool can_allocate_sampler(size_t count = 1u) const noexcept;
    [[nodiscard]] bool can_allocate_memory(uint64_t alloc_bytes, bool host_visible) const noexcept;
    [[nodiscard]] bool can_allocate_shader_module(size_t count = 1u) const noexcept;
    [[nodiscard]] bool can_allocate_descriptor_set_layout(size_t count = 1u) const noexcept;
    [[nodiscard]] bool can_allocate_pipeline_layout(size_t count = 1u) const noexcept;
    [[nodiscard]] bool can_allocate_descriptor_pool(size_t count = 1u) const noexcept;
    [[nodiscard]] bool can_allocate_descriptor_set(size_t count = 1u) const noexcept;
    [[nodiscard]] bool can_allocate_descriptor_update_template(size_t count = 1u) const noexcept;
    [[nodiscard]] bool can_allocate_render_pass(size_t count = 1u) const noexcept;
    [[nodiscard]] bool can_allocate_framebuffer(size_t count = 1u) const noexcept;
    [[nodiscard]] bool can_allocate_pipeline(size_t count = 1u) const noexcept;
    [[nodiscard]] bool can_allocate_command_pool(size_t count = 1u) const noexcept;
    [[nodiscard]] bool can_allocate_command_buffer(size_t count = 1u) const noexcept;
    [[nodiscard]] bool can_allocate_fence(size_t count = 1u) const noexcept;
    [[nodiscard]] bool can_allocate_semaphore(size_t count = 1u) const noexcept;
    [[nodiscard]] bool can_allocate_event(size_t count = 1u) const noexcept;
    [[nodiscard]] bool can_allocate_query_pool(size_t count = 1u) const noexcept;

    // Insertion & lookup helpers (caller holds mutex() unless noted otherwise)
    [[nodiscard]] uint64_t add_buffer(BufferEntry entry);
    [[nodiscard]] BufferEntry* find_buffer(uint64_t id) noexcept;
    [[nodiscard]] bool erase_buffer(uint64_t id) noexcept;

    [[nodiscard]] uint64_t add_buffer_view(BufferViewEntry entry);
    [[nodiscard]] BufferViewEntry* find_buffer_view(uint64_t id) noexcept;
    [[nodiscard]] bool erase_buffer_view(uint64_t id) noexcept;

    [[nodiscard]] uint64_t add_image(ImageEntry entry);
    [[nodiscard]] ImageEntry* find_image(uint64_t id) noexcept;
    [[nodiscard]] bool erase_image(uint64_t id) noexcept;

    void set_transcoded_image(uint64_t image_id, TranscodedImageInfo info);
    [[nodiscard]] const TranscodedImageInfo* find_transcoded_image(uint64_t image_id) const noexcept;
    void erase_transcoded_image(uint64_t image_id) noexcept;

    void set_swapchain_binding(uint64_t image_id, SwapchainBindingInfo info);
    [[nodiscard]] const SwapchainBindingInfo* find_swapchain_binding(uint64_t image_id) const noexcept;
    [[nodiscard]] SwapchainBindingInfo* find_swapchain_binding_mut(uint64_t image_id) noexcept;
    void set_swapchain_pending_ticket(uint64_t image_id, uint64_t ticket) noexcept;
    [[nodiscard]] bool erase_swapchain_binding(uint64_t image_id, SwapchainBindingInfo& out_removed) noexcept;

    [[nodiscard]] uint64_t add_image_view(ImageViewEntry entry);
    [[nodiscard]] ImageViewEntry* find_image_view(uint64_t id) noexcept;
    [[nodiscard]] bool erase_image_view(uint64_t id) noexcept;

    [[nodiscard]] uint64_t add_sampler(SamplerEntry entry);
    [[nodiscard]] SamplerEntry* find_sampler(uint64_t id) noexcept;
    [[nodiscard]] bool erase_sampler(uint64_t id) noexcept;

    [[nodiscard]] uint64_t add_memory(MemoryEntry entry);
    [[nodiscard]] MemoryEntry* find_memory(uint64_t id) noexcept;
    [[nodiscard]] bool erase_memory(uint64_t id) noexcept;

    [[nodiscard]] uint64_t add_shader_module(ShaderModuleEntry entry);
    [[nodiscard]] ShaderModuleEntry* find_shader_module(uint64_t id) noexcept;
    [[nodiscard]] bool erase_shader_module(uint64_t id) noexcept;

    [[nodiscard]] uint64_t add_descriptor_set_layout(DescriptorSetLayoutEntry entry);
    [[nodiscard]] DescriptorSetLayoutEntry* find_descriptor_set_layout(uint64_t id) noexcept;
    [[nodiscard]] bool erase_descriptor_set_layout(uint64_t id) noexcept;

    [[nodiscard]] uint64_t add_pipeline_layout(PipelineLayoutEntry entry);
    [[nodiscard]] PipelineLayoutEntry* find_pipeline_layout(uint64_t id) noexcept;
    [[nodiscard]] bool erase_pipeline_layout(uint64_t id) noexcept;

    [[nodiscard]] uint64_t add_descriptor_pool(DescriptorPoolEntry entry);
    [[nodiscard]] DescriptorPoolEntry* find_descriptor_pool(uint64_t id) noexcept;
    [[nodiscard]] uint32_t erase_descriptor_sets_for_pool(uint64_t pool_id) noexcept;
    [[nodiscard]] bool erase_descriptor_pool(uint64_t id) noexcept;

    [[nodiscard]] uint64_t add_descriptor_set(DescriptorSetEntry entry);
    [[nodiscard]] DescriptorSetEntry* find_descriptor_set(uint64_t id) noexcept;
    [[nodiscard]] bool erase_descriptor_set(uint64_t id) noexcept;

    [[nodiscard]] uint64_t add_descriptor_update_template(DescriptorUpdateTemplateEntry entry);
    [[nodiscard]] DescriptorUpdateTemplateEntry* find_descriptor_update_template(uint64_t id) noexcept;
    [[nodiscard]] bool erase_descriptor_update_template(uint64_t id) noexcept;

    [[nodiscard]] uint64_t add_render_pass(RenderPassEntry entry);
    [[nodiscard]] RenderPassEntry* find_render_pass(uint64_t id) noexcept;
    [[nodiscard]] bool erase_render_pass(uint64_t id) noexcept;

    [[nodiscard]] uint64_t add_framebuffer(FramebufferEntry entry);
    [[nodiscard]] FramebufferEntry* find_framebuffer(uint64_t id) noexcept;
    [[nodiscard]] bool erase_framebuffer(uint64_t id) noexcept;

    [[nodiscard]] uint64_t add_pipeline(PipelineEntry entry);
    [[nodiscard]] PipelineEntry* find_pipeline(uint64_t id) noexcept;
    [[nodiscard]] bool erase_pipeline(uint64_t id) noexcept;

    [[nodiscard]] uint64_t add_command_pool(CommandPoolEntry entry);
    [[nodiscard]] CommandPoolEntry* find_command_pool(uint64_t id) noexcept;
    [[nodiscard]] uint32_t erase_command_buffers_for_pool(uint64_t pool_id) noexcept;
    [[nodiscard]] bool erase_command_pool(uint64_t id) noexcept;

    [[nodiscard]] uint64_t add_command_buffer(CommandBufferEntry entry);
    [[nodiscard]] CommandBufferEntry* find_command_buffer(uint64_t id) noexcept;
    [[nodiscard]] bool erase_command_buffer(uint64_t id) noexcept;

    [[nodiscard]] uint64_t add_fence(FenceEntry entry);
    [[nodiscard]] FenceEntry* find_fence(uint64_t id) noexcept;
    [[nodiscard]] bool erase_fence(uint64_t id) noexcept;

    [[nodiscard]] uint64_t add_semaphore(SemaphoreEntry entry);
    [[nodiscard]] SemaphoreEntry* find_semaphore(uint64_t id) noexcept;
    [[nodiscard]] bool erase_semaphore(uint64_t id) noexcept;

    [[nodiscard]] uint64_t add_event(EventEntry entry);
    [[nodiscard]] EventEntry* find_event(uint64_t id) noexcept;
    [[nodiscard]] bool erase_event(uint64_t id) noexcept;

    [[nodiscard]] uint64_t add_query_pool(QueryPoolEntry entry);
    [[nodiscard]] QueryPoolEntry* find_query_pool(uint64_t id) noexcept;
    [[nodiscard]] bool erase_query_pool(uint64_t id) noexcept;

private:
    friend struct VulkanSessionRegistry;

    void destroy_all_handles_internal() noexcept;

    VulkanHostServices services_;
    mutable std::mutex mutex_;
    std::atomic<bool> abort_requested_{false};
    bool registered_with_registry_ = false;
    bool destroyed_ = false;

    uint64_t next_handle_id_ = 1ULL;
    uint64_t host_visible_memory_bytes_ = 0ULL;
    uint64_t total_memory_bytes_ = 0ULL;
    std::atomic<uint32_t> session_live_handles_{0u};

    std::unordered_map<uint64_t, BufferEntry> buffers_;
    std::unordered_map<uint64_t, BufferViewEntry> buffer_views_;
    std::unordered_map<uint64_t, ImageEntry> images_;
    std::unordered_map<uint64_t, ImageViewEntry> image_views_;
    std::unordered_map<uint64_t, SamplerEntry> samplers_;
    std::unordered_map<uint64_t, MemoryEntry> memories_;
    std::unordered_map<uint64_t, ShaderModuleEntry> shader_modules_;
    std::unordered_map<uint64_t, DescriptorSetLayoutEntry> descriptor_set_layouts_;
    std::unordered_map<uint64_t, PipelineLayoutEntry> pipeline_layouts_;
    std::unordered_map<uint64_t, DescriptorPoolEntry> descriptor_pools_;
    std::unordered_map<uint64_t, DescriptorSetEntry> descriptor_sets_;
    std::unordered_map<uint64_t, DescriptorUpdateTemplateEntry> descriptor_update_templates_;
    std::unordered_map<uint64_t, RenderPassEntry> render_passes_;
    std::unordered_map<uint64_t, FramebufferEntry> framebuffers_;
    std::unordered_map<uint64_t, PipelineEntry> pipelines_;
    std::unordered_map<uint64_t, CommandPoolEntry> command_pools_;
    std::unordered_map<uint64_t, CommandBufferEntry> command_buffers_;
    std::unordered_map<uint64_t, FenceEntry> fences_;
    std::unordered_map<uint64_t, SemaphoreEntry> semaphores_;
    std::unordered_map<uint64_t, EventEntry> events_;
    std::unordered_map<uint64_t, QueryPoolEntry> query_pools_;
    std::unordered_map<uint64_t, TranscodedImageInfo> transcoded_images_;
    std::unordered_map<uint64_t, SwapchainBindingInfo> swapchain_bindings_;
};

} // namespace qiv::gfx

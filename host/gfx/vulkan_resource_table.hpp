// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#ifdef _WIN32
#ifndef VK_USE_PLATFORM_WIN32_KHR
#define VK_USE_PLATFORM_WIN32_KHR
#endif
#endif
#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include <vulkan/vulkan.h>

#include <qiv/gfx/vk_wire_codec.hpp>
#include "devices/guest_principal.hpp"
#include "gfx/vulkan_retire_queue.hpp"
#include "gfx/vulkan_spirv_validator.hpp"
#include "vk_qiv_dispatch.hpp"

#ifdef _WIN32
#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>
#endif

#include <algorithm>
#include <atomic>
#include <cassert>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <vector>

namespace qiv::gfx {

class AngleBackend;
class TextureTranscoder;
class VulkanResourceTable;
class VulkanSyncThread;

inline constexpr uint32_t kPoolIdleWaitMs = 2000u;

enum class WaitVerdict : uint8_t {
    Ready = 0u,
    Park = 1u,
    Refuse = 2u,
};

struct SemaphoreSignalState {
    bool timeline = false;
    bool binary_signal_pending = false; // a submitted signal that no wait has consumed
    uint64_t timeline_promised = 0ULL;  // highest value a submitted signal or vkSignalSemaphore reaches
};

[[nodiscard]] constexpr WaitVerdict judge_wait(const SemaphoreSignalState& s, uint64_t value) noexcept {
    if (!s.timeline) {
        return s.binary_signal_pending ? WaitVerdict::Ready : WaitVerdict::Refuse;
    }
    return (value <= s.timeline_promised) ? WaitVerdict::Ready : WaitVerdict::Park;
}

// Releases table.mutex() across bounded waits on sync/bridge completion so destroy_all()
// or abort requests never stall behind an in-flight wait, then re-acquires it on exit.
struct ScopedTableUnlockForWait {
    explicit ScopedTableUnlockForWait(std::unique_lock<std::mutex>& lock) noexcept : lock_(lock) {
        if (lock_.owns_lock()) {
            lock_.unlock();
        }
    }
    ~ScopedTableUnlockForWait() noexcept {
        if (!lock_.owns_lock()) {
            lock_.lock();
        }
    }
    ScopedTableUnlockForWait(const ScopedTableUnlockForWait&) = delete;
    ScopedTableUnlockForWait& operator=(const ScopedTableUnlockForWait&) = delete;

private:
    std::unique_lock<std::mutex>& lock_;
};

// Tracks all live per-session VulkanResourceTable instances for a VulkanBackend so that
// VulkanBackend::shutdown() drains and destroys active session handles prior to vkDestroyDevice,
// while abrupt session teardown can safely destroy handles independently.
struct VulkanSessionRegistry {
    std::mutex mutex;
    std::condition_variable cv;
    bool device_alive = true;
    uint32_t pending_cleanups = 0u;
    std::vector<VulkanResourceTable*> active_tables;

    // Process-wide and per-uid resource quotas shared across all sessions on one VulkanBackend.
    uint64_t max_global_memory_bytes = 4ULL * 1024ULL * 1024ULL * 1024ULL;
    uint64_t reserved_system_memory_bytes = 512ULL * 1024ULL * 1024ULL;
    uint64_t max_per_app_uid_memory_bytes = 2ULL * 1024ULL * 1024ULL * 1024ULL;
    uint64_t max_global_mapped_bytes = 1ULL * 1024ULL * 1024ULL * 1024ULL;
    uint64_t reserved_system_mapped_bytes = 256ULL * 1024ULL * 1024ULL;
    uint64_t max_per_app_uid_mapped_bytes = 512ULL * 1024ULL * 1024ULL;
    uint32_t max_global_handles = 65536u;
    std::atomic<uint64_t> global_memory_bytes{0ULL};
    std::atomic<uint64_t> global_mapped_bytes{0ULL};
    std::atomic<uint32_t> global_handles{0u};

    [[nodiscard]] bool can_reserve_memory(
        uint64_t bytes,
        bool host_visible,
        qiv::devices::GuestPrincipal principal = {}) const noexcept;
    [[nodiscard]] bool try_reserve_memory(
        uint64_t bytes,
        bool host_visible,
        qiv::devices::GuestPrincipal principal = {}) noexcept;
    void release_memory(
        uint64_t bytes,
        bool host_visible,
        qiv::devices::GuestPrincipal principal = {}) noexcept;
    void release_memory_split(
        uint64_t total_bytes,
        uint64_t mapped_bytes,
        qiv::devices::GuestPrincipal principal = {}) noexcept;
    [[nodiscard]] uint64_t uid_memory_bytes(uint32_t uid) const noexcept;
    [[nodiscard]] uint64_t uid_mapped_bytes(uint32_t uid) const noexcept;
    [[nodiscard]] size_t tracked_memory_uid_count() const noexcept;
    [[nodiscard]] bool try_reserve_handles(uint32_t count) noexcept;
    void release_handles(uint32_t count) noexcept;

    [[nodiscard]] bool register_table(VulkanResourceTable* table) noexcept;
    // Removes `table` from `active_tables` and increments `pending_cleanups` when found.
    [[nodiscard]] bool begin_unregister(VulkanResourceTable* table) noexcept;
    void finish_unregister() noexcept;
    void destroy_all_active_tables() noexcept;
    void defer_until_device_idle(std::function<void()> cleanup);
    void release_after_device_idle() noexcept;

private:
    struct UidMemoryUsage {
        uint64_t total_bytes = 0ULL;
        uint64_t mapped_bytes = 0ULL;
    };

    [[nodiscard]] bool can_reserve_memory_locked(
        uint64_t bytes,
        bool host_visible,
        qiv::devices::GuestPrincipal principal) const noexcept;

    mutable std::mutex memory_quota_mutex_;
    uint64_t system_memory_bytes_ = 0ULL;
    uint64_t app_memory_bytes_ = 0ULL;
    uint64_t system_mapped_bytes_ = 0ULL;
    uint64_t app_mapped_bytes_ = 0ULL;
    std::unordered_map<uint32_t, UidMemoryUsage> per_uid_memory_;

    std::mutex deferred_mutex_;
    std::vector<std::function<void()>> deferred_;
};

struct VulkanHostServices {
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice physical_device = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t graphics_queue_family = 0u;
    VkPipelineCache pipeline_cache = VK_NULL_HANDLE;
    VkCommandPool transient_cmd_pool = VK_NULL_HANDLE;
    std::mutex* transient_cmd_pool_mutex = nullptr;
    const QivVkDispatchTable* vk = nullptr;
    VkPhysicalDeviceMemoryProperties memory_properties{};
    uint32_t device_local_type_index = UINT32_MAX;
    uint32_t host_coherent_type_index = UINT32_MAX;
    uint32_t device_local_type_mask = 0u;
    uint32_t host_coherent_type_mask = 0u;
    uint64_t non_coherent_atom_size = 64ULL;
    uint64_t max_buffer_size = 1ULL << 30;
    VkPhysicalDeviceLimits device_limits{};
    bool has_device_limits = false;
    uint32_t subgroup_supported_operations = 0u;
    bool host_native_etc2 = false;
    bool host_native_astc_ldr = false;
    bool timeline_semaphore_enabled = false;
    bool dynamic_rendering_enabled = false;
    bool imageless_framebuffer_enabled = false;
    bool inline_uniform_block_enabled = false;
    bool extended_dynamic_state_enabled = false;
    bool extended_dynamic_state2_enabled = false;
    bool bda_enabled = false;
    bool subgroup_size_control_enabled = false;
    bool compute_full_subgroups_enabled = false;
    PFN_vkGetBufferDeviceAddress vkGetBufferDeviceAddress = nullptr;
    std::shared_ptr<void> device_lease_keepalive;
    std::atomic<uint32_t>* device_pending_retirements = nullptr;
#ifdef _WIN32
    ID3D11Device* ui_device = nullptr;
    ID3D11DeviceContext* compute_context = nullptr;
#endif
    TextureTranscoder* transcoder = nullptr;
    std::mutex* transcoder_mutex = nullptr;
    AngleBackend* angle_backend = nullptr;
    VulkanSyncThread* sync_thread = nullptr;
    std::mutex* queue_mutex = nullptr;
    std::atomic<uint32_t>* live_vk_handles = nullptr;
    std::atomic<uint64_t>* next_sync_serial = nullptr;
    std::atomic<uint64_t>* vk_submissions_count = nullptr;
    // Total compiled Vulkan graphics/compute pipelines (drives periodic VkPipelineCache persistence & telemetry).
    std::atomic<uint64_t>* async_pipeline_compiles = nullptr;
    std::function<void(uint64_t)> on_pipelines_compiled;
    QivVkHostCapsPayload host_caps{};
    std::shared_ptr<VulkanSessionRegistry> session_registry;
    qiv::devices::GuestPrincipal principal{};
    // Optional per-packet wait cap (0 = uncapped; used by validation oracle fuzzing to bound waits).
    uint64_t max_wait_ns = 0ULL;
};

struct VulkanLiveCounters {
    std::atomic<uint32_t>* backend_live_handles = nullptr;
    std::shared_ptr<VulkanSessionRegistry> session_registry;
    std::atomic<uint32_t> session_live_handles{0u};

    void track(int32_t delta) noexcept {
        if (delta > 0) {
            const auto udelta = static_cast<uint32_t>(delta);
            session_live_handles.fetch_add(udelta, std::memory_order_relaxed);
            if (backend_live_handles != nullptr) {
                backend_live_handles->fetch_add(udelta, std::memory_order_relaxed);
            }
        } else if (delta < 0) {
            const auto udelta = static_cast<uint32_t>(-delta);
            session_live_handles.fetch_sub(udelta, std::memory_order_relaxed);
            if (backend_live_handles != nullptr) {
                backend_live_handles->fetch_sub(udelta, std::memory_order_relaxed);
            }
            if (session_registry) {
                session_registry->release_handles(udelta);
            }
        }
    }
};

// Reserve before calling the driver. Uncommitted credits are returned by the
// reservation; allocated handles stay charged until physical destruction.
class VulkanHandleReservation {
public:
    VulkanHandleReservation(const std::shared_ptr<VulkanLiveCounters>& counters, size_t count) noexcept;
    ~VulkanHandleReservation();

    VulkanHandleReservation(const VulkanHandleReservation&) = delete;
    VulkanHandleReservation& operator=(const VulkanHandleReservation&) = delete;

    [[nodiscard]] explicit operator bool() const noexcept { return counters_ != nullptr; }

    void commit() noexcept {
        assert(counters_ && remaining_ != 0u);
        --remaining_;
        counters_->track(1);
    }

private:
    std::shared_ptr<VulkanLiveCounters> counters_;
    uint32_t remaining_ = 0u;
};

struct TransientBufferAlloc {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
};

struct TransientStagingBatch {
    VkDevice device = VK_NULL_HANDLE;
    const QivVkDispatchTable* vk = nullptr;
    std::shared_ptr<VulkanLiveCounters> counters;
    std::vector<TransientBufferAlloc> allocs;

    TransientStagingBatch() = default;
    ~TransientStagingBatch() noexcept { destroy(); }

    TransientStagingBatch(const TransientStagingBatch&) = delete;
    TransientStagingBatch& operator=(const TransientStagingBatch&) = delete;
    TransientStagingBatch(TransientStagingBatch&&) = delete;
    TransientStagingBatch& operator=(TransientStagingBatch&&) = delete;

    void destroy() noexcept;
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
#ifdef _WIN32
    Microsoft::WRL::ComPtr<ID3D11Texture2D> d3d_texture;
    Microsoft::WRL::ComPtr<IDXGIKeyedMutex> keyed_mutex;
#endif
    VkImage vk_image = VK_NULL_HANDLE;
    VkDeviceMemory vk_memory = VK_NULL_HANDLE;
    uint32_t width = 0u;
    uint32_t height = 0u;
    uint32_t guest_vk_format = 0u;
    uint32_t host_vk_format = 0u;
    uint32_t current_layout = 0u; // VK_IMAGE_LAYOUT_UNDEFINED
    bool owned_by_external = false;
    uint64_t pending_copy_ticket = 0ULL;
    uint64_t last_submit_serial = 0ULL;
    uint64_t charged_bytes = 0ULL;
    std::shared_ptr<std::atomic<bool>> ticket_settled;
};

struct BindAdmission {
    enum class Kind : uint8_t { UseExisting, Admit, Refuse } kind = Kind::Refuse;
    uint64_t existing_image_id = 0ULL;
    uint64_t charge_bytes = 0ULL;
    VkResult refuse_with = VK_ERROR_OUT_OF_DEVICE_MEMORY;
};

// Per-session opaque uint64_t -> host Vk* handle maps with bounded capacity and
// strict reverse-dependency teardown (SIGKILL-safe).
class VulkanResourceTable : public std::enable_shared_from_this<VulkanResourceTable> {
public:
    static constexpr uint32_t kMaxPerTypeHandles = 4096u;
    static constexpr size_t kMaxSwapchainBindingsPerSession = 64u;
    static constexpr uint64_t kMaxMappedMemoryBytes = 512ULL * 1024ULL * 1024ULL;
    static constexpr uint64_t kMaxTotalSessionMemoryBytes = 2048ULL * 1024ULL * 1024ULL;

    struct BufferEntry {
        VkBuffer handle = VK_NULL_HANDLE;
        uint64_t size = 0ULL;
        uint32_t usage = 0u;
        uint32_t host_memory_type_bits = 0u;
        uint64_t mem_req_size = 0ULL;
        uint64_t mem_req_alignment = 1ULL;
        uint64_t bound_memory_id = 0ULL;
        uint64_t bound_memory_offset = 0ULL;
        uint32_t view_ref_count = 0u;
        bool pending_destroy = false;
        uint64_t last_use_serial = 0ULL;
    };

    struct BufferViewEntry {
        VkBufferView handle = VK_NULL_HANDLE;
        uint64_t buffer_id = 0ULL;
        uint64_t last_use_serial = 0ULL;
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
        uint64_t mem_req_size = 0ULL;
        uint64_t mem_req_alignment = 1ULL;
        uint64_t bound_memory_id = 0ULL;
        uint64_t bound_memory_offset = 0ULL;
        uint32_t view_ref_count = 0u;
        bool pending_destroy = false;
        bool is_swapchain_image = false;
        bool is_transcoded = false;
        uint32_t image_type = 1u; // VK_IMAGE_TYPE_2D
        uint32_t samples = 1u;    // VK_SAMPLE_COUNT_1_BIT
        uint32_t tiling = 0u;     // VK_IMAGE_TILING_OPTIMAL
        uint32_t usage = 0u;
        uint32_t flags = 0u;
        uint32_t initial_layout = 0u; // VK_IMAGE_LAYOUT_UNDEFINED
        uint32_t current_layout = 0u;
        std::unordered_map<uint32_t, uint32_t> subresource_layouts{};
        uint64_t last_use_serial = 0ULL;
    };

    struct ImageViewEntry {
        VkImageView handle = VK_NULL_HANDLE;
        uint64_t image_id = 0ULL;
        VkExtent2D extent{};
        uint32_t fb_ref_count = 0u;
        bool pending_destroy = false;
        uint32_t format = 0u;
        uint32_t view_type = 1u; // VK_IMAGE_VIEW_TYPE_2D
        uint32_t aspect_mask = 1u; // VK_IMAGE_ASPECT_COLOR_BIT
        uint32_t base_mip = 0u;
        uint32_t level_count = 1u;
        uint32_t base_layer = 0u;
        uint32_t layer_count = 1u;
        uint32_t usage = 0u;
        bool identity_swizzle = true;
        uint64_t last_use_serial = 0ULL;
    };

    struct SamplerEntry {
        VkSampler handle = VK_NULL_HANDLE;
        bool unnormalized_coordinates = false;
        uint64_t last_use_serial = 0ULL;
    };

    struct MemoryEntry {
        VkDeviceMemory handle = VK_NULL_HANDLE;
        uint64_t allocation_size = 0ULL;
        uint32_t guest_memory_type_index = 0u;
        uint32_t host_memory_type_index = 0u;
        bool host_visible = false;
        bool host_coherent = false;
        bool device_address_enabled = false;
        void* mapped_ptr = nullptr;
        uint32_t bind_count = 0u;
        bool pending_free = false;
        uint64_t dedicated_buffer_id = 0ULL;
        uint64_t dedicated_image_id = 0ULL;
        uint64_t indirect_use_serial = 0ULL;
        uint64_t last_use_serial = 0ULL;
    };

    struct ShaderModuleEntry {
        VkShaderModule handle = VK_NULL_HANDLE;
        SpirvStaticUse static_use;
        uint64_t last_use_serial = 0ULL;
    };

    struct DescriptorBindingSpec {
        uint32_t descriptor_type = 0u;
        uint32_t descriptor_count = 0u;
        uint32_t stage_flags = 0u;
        uint32_t binding_flags = 0u;
        std::vector<uint64_t> immutable_sampler_ids;
        [[nodiscard]] bool operator==(const DescriptorBindingSpec&) const = default;
    };
    using DescriptorLayoutBindings = std::unordered_map<uint32_t, DescriptorBindingSpec>;

    struct DescriptorSetLayoutDef {
        uint32_t flags = 0u;
        DescriptorLayoutBindings bindings;
        [[nodiscard]] bool operator==(const DescriptorSetLayoutDef&) const = default;
    };

    struct DescriptorSetLayoutEntry {
        VkDescriptorSetLayout handle = VK_NULL_HANDLE;
        std::shared_ptr<const DescriptorSetLayoutDef> def;
        uint64_t last_use_serial = 0ULL;
    };

    struct PushRange {
        uint32_t stage_flags = 0u;
        uint32_t offset = 0u;
        uint32_t size = 0u;
        [[nodiscard]] bool operator==(const PushRange&) const = default;
    };

    struct PipelineLayoutDef {
        std::vector<PushRange> push_ranges; // canonicalized (sorted by offset, size, stage_flags)
        std::vector<std::shared_ptr<const DescriptorSetLayoutDef>> set_layouts;

        [[nodiscard]] bool compatible_for_set(const PipelineLayoutDef& other, uint32_t set_index) const noexcept {
            if (push_ranges != other.push_ranges) {
                return false;
            }
            if (set_index >= set_layouts.size() || set_index >= other.set_layouts.size()) {
                return false;
            }
            for (uint32_t i = 0u; i <= set_index; ++i) {
                const auto& a = set_layouts[i];
                const auto& b = other.set_layouts[i];
                if (!a || !b || !(*a == *b)) {
                    return false;
                }
            }
            return true;
        }
    };

    struct PipelineLayoutEntry {
        VkPipelineLayout handle = VK_NULL_HANDLE;
        std::shared_ptr<const PipelineLayoutDef> def;
        uint64_t last_use_serial = 0ULL;
    };

    struct DescriptorPoolEntry {
        VkDescriptorPool handle = VK_NULL_HANDLE;
        bool allow_free_sets = false;
        uint64_t last_use_serial = 0ULL;
    };

    struct DescriptorSlotResources {
        uint64_t sampler_id = 0ULL;
        uint64_t image_view_id = 0ULL;
        uint32_t image_layout = 0u;
        uint64_t buffer_id = 0ULL;
        uint64_t buffer_view_id = 0ULL;
    };
    using DescriptorSlots = std::map<uint64_t, DescriptorSlotResources>;
    static constexpr size_t kMaxTrackedDescriptorSlots = 262144u;
    [[nodiscard]] static constexpr uint64_t descriptor_slot_key(
        uint32_t binding, uint32_t index) noexcept {
        return (static_cast<uint64_t>(binding) << 32u) | static_cast<uint64_t>(index);
    }

    struct DescriptorSetEntry {
        VkDescriptorSet handle = VK_NULL_HANDLE;
        uint64_t pool_id = 0ULL;
        std::shared_ptr<const DescriptorSetLayoutDef> layout_def;
        uint64_t update_generation = 0ULL;
        size_t slot_capacity = 0u;
        DescriptorSlots slots;
        uint64_t last_use_serial = 0ULL;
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
        std::shared_ptr<const DescriptorSetLayoutDef> layout_def;
        std::vector<TemplateBindingSlot> slots;
        size_t packed_buffer_bytes = 0u;
        uint64_t last_use_serial = 0ULL;
    };

    struct SubpassAttachmentLayout {
        uint32_t attachment = 0u;
        uint32_t layout = 0u;
        bool has_stencil_layout = false;
        uint32_t stencil_layout = 0u;
    };

    struct RenderPassSubpassMeta {
        uint32_t color_attachment_count = 0u;
        bool has_depth_stencil = false;
        uint32_t sample_count = 0u;
        std::vector<SubpassAttachmentLayout> attachment_layouts{};
    };

    struct SubpassCompatSig {
        uint32_t flags = 0u;
        uint32_t view_mask = 0u;
        std::vector<uint32_t> inputs{};
        std::vector<uint32_t> colors{};
        std::vector<uint32_t> resolves{};
        uint32_t depth_stencil = VK_ATTACHMENT_UNUSED;
        uint32_t depth_stencil_resolve = VK_ATTACHMENT_UNUSED;
        uint32_t depth_resolve_mode = 0u;
        uint32_t stencil_resolve_mode = 0u;
        std::vector<uint32_t> preserve{};
        [[nodiscard]] bool operator==(const SubpassCompatSig&) const = default;
    };

    struct SubpassDepCompatSig {
        uint32_t src_subpass = 0u;
        uint32_t dst_subpass = 0u;
        uint32_t src_stage_mask = 0u;
        uint32_t dst_stage_mask = 0u;
        uint32_t src_access_mask = 0u;
        uint32_t dst_access_mask = 0u;
        uint32_t dependency_flags = 0u;
        int32_t view_offset = 0;
        [[nodiscard]] bool operator==(const SubpassDepCompatSig&) const = default;
    };

    struct RenderPassCompatSig {
        uint32_t flags = 0u;
        std::vector<uint32_t> attachment_formats{};
        std::vector<uint32_t> attachment_samples{};
        std::vector<uint32_t> attachment_flags{};
        std::vector<SubpassCompatSig> subpasses{};
        std::vector<SubpassDepCompatSig> dependencies{};
        std::vector<uint32_t> correlated_view_masks{};
        [[nodiscard]] bool operator==(const RenderPassCompatSig&) const = default;
    };

    struct RenderPassEntry {
        VkRenderPass handle = VK_NULL_HANDLE;
        std::vector<uint32_t> attachment_final_layouts{};
        std::vector<uint32_t> attachment_initial_layouts{};
        std::vector<uint32_t> attachment_final_stencil_layouts{};
        std::vector<uint32_t> attachment_initial_stencil_layouts{};
        std::vector<uint32_t> attachment_formats{};
        std::vector<uint32_t> attachment_samples{};
        std::vector<uint32_t> attachment_required_usage{};
        std::vector<RenderPassSubpassMeta> subpasses{};
        std::shared_ptr<const RenderPassCompatSig> compat_sig;
        uint32_t min_clear_value_count = 0u;
        uint32_t subpass_count = 1u;
        uint64_t last_use_serial = 0ULL;
    };

    struct FramebufferEntry {
        VkFramebuffer handle = VK_NULL_HANDLE;
        uint64_t render_pass_id = 0ULL;
        std::shared_ptr<const RenderPassCompatSig> compat_sig;
        uint32_t width = 0u;
        uint32_t height = 0u;
        uint32_t layers = 1u;
        std::optional<std::vector<VkExtent2D>> imageless_attachment_extents;
        std::vector<uint32_t> imageless_attachment_usages;
        std::vector<uint32_t> imageless_attachment_flags;
        std::vector<uint64_t> view_ids;
        std::vector<uint64_t> image_ids;
        uint64_t last_use_serial = 0ULL;

        [[nodiscard]] bool contains_render_area(const VkRect2D& area) const noexcept {
            if (area.offset.x < 0 || area.offset.y < 0 ||
                area.extent.width == 0u || area.extent.height == 0u) {
                return false;
            }
            const auto x = static_cast<uint32_t>(area.offset.x);
            const auto y = static_cast<uint32_t>(area.offset.y);
            return x <= width && y <= height &&
                   area.extent.width <= width - x && area.extent.height <= height - y;
        }

        [[nodiscard]] bool accepts_attachment_overrides(size_t count) const noexcept {
            return count == (imageless_attachment_extents ? imageless_attachment_extents->size() : 0u);
        }

        [[nodiscard]] bool matches_attachment_extent(size_t slot, VkExtent2D extent) const noexcept {
            if (!imageless_attachment_extents || slot >= imageless_attachment_extents->size()) {
                return false;
            }
            const auto& required = (*imageless_attachment_extents)[slot];
            return extent.width == required.width && extent.height == required.height;
        }
    };

    struct VertexBindingMask {
        std::vector<uint64_t> words;

        void reset(uint32_t max_bindings = 0u) {
            words.assign((static_cast<size_t>(max_bindings) + 63u) / 64u, 0ULL);
        }

        void clear() noexcept {
            for (uint64_t& w : words) {
                w = 0ULL;
            }
        }

        void set(uint32_t binding) {
            const size_t word_idx = static_cast<size_t>(binding) / 64u;
            if (word_idx >= words.size()) {
                words.resize(word_idx + 1u, 0ULL);
            }
            words[word_idx] |= (uint64_t{1ULL} << (binding % 64u));
        }

        [[nodiscard]] bool test(uint32_t binding) const noexcept {
            const size_t word_idx = static_cast<size_t>(binding) / 64u;
            if (word_idx >= words.size()) {
                return false;
            }
            return (words[word_idx] & (uint64_t{1ULL} << (binding % 64u))) != 0ULL;
        }

        [[nodiscard]] bool contains_all(const VertexBindingMask& needed) const noexcept {
            for (size_t i = 0u; i < needed.words.size(); ++i) {
                const uint64_t req = needed.words[i];
                if (req == 0ULL) {
                    continue;
                }
                const uint64_t have = (i < words.size()) ? words[i] : 0ULL;
                if ((req & ~have) != 0ULL) {
                    return false;
                }
            }
            return true;
        }
    };

    enum class DynStateBit : uint32_t {
        Viewport = 1u << 0u,
        Scissor = 1u << 1u,
        LineWidth = 1u << 2u,
        DepthBias = 1u << 3u,
        BlendConstants = 1u << 4u,
        DepthBounds = 1u << 5u,
        StencilCompareMask = 1u << 6u,
        StencilWriteMask = 1u << 7u,
        StencilReference = 1u << 8u,
        CullMode = 1u << 9u,
        FrontFace = 1u << 10u,
        PrimitiveTopology = 1u << 11u,
        ViewportWithCount = 1u << 12u,
        ScissorWithCount = 1u << 13u,
        VertexInputBindingStride = 1u << 14u,
        DepthTestEnable = 1u << 15u,
        DepthWriteEnable = 1u << 16u,
        DepthCompareOp = 1u << 17u,
        DepthBoundsTestEnable = 1u << 18u,
        StencilTestEnable = 1u << 19u,
        StencilOp = 1u << 20u,
        RasterizerDiscardEnable = 1u << 21u,
        DepthBiasEnable = 1u << 22u,
        PrimitiveRestartEnable = 1u << 23u,
    };

    [[nodiscard]] static constexpr uint32_t dyn_state_bit(uint32_t d) noexcept {
        switch (static_cast<VkDynamicState>(d)) {
            case VK_DYNAMIC_STATE_VIEWPORT: return static_cast<uint32_t>(DynStateBit::Viewport);
            case VK_DYNAMIC_STATE_SCISSOR: return static_cast<uint32_t>(DynStateBit::Scissor);
            case VK_DYNAMIC_STATE_LINE_WIDTH: return static_cast<uint32_t>(DynStateBit::LineWidth);
            case VK_DYNAMIC_STATE_DEPTH_BIAS: return static_cast<uint32_t>(DynStateBit::DepthBias);
            case VK_DYNAMIC_STATE_BLEND_CONSTANTS: return static_cast<uint32_t>(DynStateBit::BlendConstants);
            case VK_DYNAMIC_STATE_DEPTH_BOUNDS: return static_cast<uint32_t>(DynStateBit::DepthBounds);
            case VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK: return static_cast<uint32_t>(DynStateBit::StencilCompareMask);
            case VK_DYNAMIC_STATE_STENCIL_WRITE_MASK: return static_cast<uint32_t>(DynStateBit::StencilWriteMask);
            case VK_DYNAMIC_STATE_STENCIL_REFERENCE: return static_cast<uint32_t>(DynStateBit::StencilReference);
            case VK_DYNAMIC_STATE_CULL_MODE: return static_cast<uint32_t>(DynStateBit::CullMode);
            case VK_DYNAMIC_STATE_FRONT_FACE: return static_cast<uint32_t>(DynStateBit::FrontFace);
            case VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY: return static_cast<uint32_t>(DynStateBit::PrimitiveTopology);
            case VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT: return static_cast<uint32_t>(DynStateBit::ViewportWithCount);
            case VK_DYNAMIC_STATE_SCISSOR_WITH_COUNT: return static_cast<uint32_t>(DynStateBit::ScissorWithCount);
            case VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE: return static_cast<uint32_t>(DynStateBit::VertexInputBindingStride);
            case VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE: return static_cast<uint32_t>(DynStateBit::DepthTestEnable);
            case VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE: return static_cast<uint32_t>(DynStateBit::DepthWriteEnable);
            case VK_DYNAMIC_STATE_DEPTH_COMPARE_OP: return static_cast<uint32_t>(DynStateBit::DepthCompareOp);
            case VK_DYNAMIC_STATE_DEPTH_BOUNDS_TEST_ENABLE: return static_cast<uint32_t>(DynStateBit::DepthBoundsTestEnable);
            case VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE: return static_cast<uint32_t>(DynStateBit::StencilTestEnable);
            case VK_DYNAMIC_STATE_STENCIL_OP: return static_cast<uint32_t>(DynStateBit::StencilOp);
            case VK_DYNAMIC_STATE_RASTERIZER_DISCARD_ENABLE: return static_cast<uint32_t>(DynStateBit::RasterizerDiscardEnable);
            case VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE: return static_cast<uint32_t>(DynStateBit::DepthBiasEnable);
            case VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE: return static_cast<uint32_t>(DynStateBit::PrimitiveRestartEnable);
            default: return 0u;
        }
    }

    struct PipelineEntry {
        VkPipeline handle = VK_NULL_HANDLE;
        uint32_t bind_point = 0u;
        bool allows_derivatives = false;
        bool allow_dispatch_base = false;
        uint32_t primitive_topology = 0u;
        bool primitive_restart_enable = false;
        bool dyn_primitive_topology = false;
        bool dyn_primitive_restart = false;
        uint32_t dynamic_state_mask = 0u;
        uint32_t static_viewport_count = 0u;
        uint32_t static_scissor_count = 0u;
        uint32_t static_polygon_mode = 0u;
        uint32_t static_cull_mode = 0u;
        bool static_rasterizer_discard = false;
        bool static_depth_bias_enable = false;
        bool static_depth_test_enable = false;
        bool static_depth_bounds_test_enable = false;
        bool static_stencil_test_enable = false;
        bool uses_blend_constants = false;
        bool has_geom_or_tess = false;
        bool can_emit_point_size = true;
        bool uses_dynamic_rendering = false;
        uint32_t render_pass_subpass = 0u;
        std::shared_ptr<const RenderPassCompatSig> render_pass_compat_sig{};
        uint32_t rasterization_samples = 1u;
        uint32_t dyn_rendering_view_mask = 0u;
        std::vector<uint32_t> dyn_rendering_color_formats{};
        uint32_t dyn_rendering_depth_format = 0u;
        uint32_t dyn_rendering_stencil_format = 0u;
        VertexBindingMask vertex_bindings_needed;
        std::unordered_map<uint32_t, uint64_t> vertex_binding_min_stride;
        std::shared_ptr<const PipelineLayoutDef> layout_def;
        std::vector<uint32_t> used_descriptor_sets{};
        std::vector<SpirvDescriptorBindingUse> used_bindings{};
        uint64_t last_use_serial = 0ULL;
    };

    struct CommandPoolEntry {
        VkCommandPool handle = VK_NULL_HANDLE;
        uint32_t flags = 0u;
        uint64_t last_use_serial = 0ULL;
    };

    struct SecondaryCbRef {
        uint64_t cb_id = 0ULL;
        uint64_t record_epoch = 0ULL;
    };

    enum class RecordedResourceType {
        Buffer,
        Image,
        ImageView,
        DescriptorSet,
        Pipeline,
        PipelineLayout,
        RenderPass,
        Framebuffer,
        Event,
        QueryPool,
    };

    struct RecordedResource {
        RecordedResourceType type;
        uint64_t descriptor_generation = 0ULL;
    };
    using RecordedResources = std::unordered_map<uint64_t, RecordedResource>;

    using ImageSubresourceLayoutMap = std::unordered_map<uint64_t, std::unordered_map<uint32_t, uint32_t>>;

    struct RecordedClearBounds {
        bool has_clear_rect = false;
        int32_t min_x = 0;
        int32_t min_y = 0;
        int64_t max_x2 = 0;
        int64_t max_y2 = 0;
        uint64_t max_end_layer = 0ULL;
        bool has_clear_color_attachment = false;
        uint32_t max_color_attachment = 0u;

        void reset() noexcept { *this = RecordedClearBounds{}; }

        void note_color_attachment(uint32_t att) noexcept {
            if (!has_clear_color_attachment || att > max_color_attachment) {
                has_clear_color_attachment = true;
                max_color_attachment = att;
            }
        }

        void note_clear_rect(
            int32_t x, int32_t y, int64_t x2, int64_t y2, uint64_t end_layer) noexcept {
            if (!has_clear_rect) {
                has_clear_rect = true;
                min_x = x;
                min_y = y;
                max_x2 = x2;
                max_y2 = y2;
                max_end_layer = end_layer;
            } else {
                min_x = std::min(min_x, x);
                min_y = std::min(min_y, y);
                max_x2 = std::max(max_x2, x2);
                max_y2 = std::max(max_y2, y2);
                max_end_layer = std::max(max_end_layer, end_layer);
            }
        }
    };

    enum class EventSignalKind : uint8_t {
        Reset = 0u,
        HostSet = 1u,
        CmdSetV1 = 2u,
        CmdSetV2 = 3u,
    };

    struct EventSignalState {
        EventSignalKind kind = EventSignalKind::Reset;
        uint32_t v1_stage_mask = 0u;
        std::vector<uint8_t> v2_dep_canonical;
        [[nodiscard]] bool operator==(const EventSignalState&) const = default;
    };

    struct RecordedEventOp {
        enum class Op : uint8_t { SetV1, SetV2, Reset, WaitV1, WaitV2 } op = Op::Reset;
        uint64_t event_id = 0ULL;
        std::vector<uint64_t> wait_event_ids;
        uint32_t stage_mask = 0u;
        bool v2_has_non_host_src = false;
        std::vector<uint8_t> dep_v2_canonical;
    };

    struct DynamicRenderingAttachmentSig {
        bool present = false;
        uint64_t image_view_id = 0ULL;
        uint32_t image_layout = 0u;
        uint32_t resolve_mode = 0u;
        uint64_t resolve_image_view_id = 0ULL;
        uint32_t resolve_image_layout = 0u;
        [[nodiscard]] bool operator==(const DynamicRenderingAttachmentSig&) const = default;
    };

    struct DynamicRenderingSignature {
        int32_t area_x = 0;
        int32_t area_y = 0;
        uint32_t area_w = 0u;
        uint32_t area_h = 0u;
        uint32_t layer_count = 0u;
        uint32_t view_mask = 0u;
        std::vector<DynamicRenderingAttachmentSig> color_atts;
        DynamicRenderingAttachmentSig depth_att;
        DynamicRenderingAttachmentSig stencil_att;
        [[nodiscard]] bool operator==(const DynamicRenderingSignature&) const = default;
    };

    struct RecordedQueryOp {
        enum class Op : uint8_t { Reset, Write, Copy, CopyWait } op = Op::Reset;
        uint64_t qp_id = 0ULL;
        uint32_t first_query = 0u;
        uint32_t query_count = 0u;
    };

    struct RecordedIndirectOp {
        enum class Kind : uint8_t {
            DrawIndirect,
            DrawIndexedIndirect,
            DrawIndirectCount,
            DrawIndexedIndirectCount,
            DispatchIndirect,
        } kind = Kind::DrawIndirect;
        uint64_t buffer_id = 0ULL;
        uint64_t offset = 0ULL;
        uint32_t draw_count = 0u;
        uint32_t stride = 0u;
        uint64_t count_buffer_id = 0ULL;
        uint64_t count_offset = 0ULL;
    };

    struct CommandBufferEntry {
        VkCommandBuffer handle = VK_NULL_HANDLE;
        uint64_t pool_id = 0ULL;
        uint32_t level = 0u;
        uint32_t begin_flags = 0u;
        uint64_t record_epoch = 0ULL;
        bool has_recorded_commands = false;
        bool valid_executable = false;
        bool begun_since_reset = false;
        bool inherited_dynamic_rendering = false;
        bool starts_resuming_rendering = false;
        bool ends_suspended_rendering = false;
        DynamicRenderingSignature start_resume_sig;
        DynamicRenderingSignature end_suspend_sig;
        uint64_t inherited_render_pass_id = 0ULL;
        uint32_t inherited_subpass = 0u;
        uint64_t inherited_framebuffer_id = 0ULL;
        uint32_t inherited_dyn_flags = 0u;
        uint32_t inherited_dyn_view_mask = 0u;
        std::vector<uint32_t> inherited_dyn_color_formats;
        uint32_t inherited_dyn_depth_format = 0u;
        uint32_t inherited_dyn_stencil_format = 0u;
        uint32_t inherited_dyn_samples = 0u;
        RecordedClearBounds recorded_clears;
        std::shared_ptr<TransientStagingBatch> recorded_staging;
        std::vector<uint64_t> touched_swapchain_image_ids;
        std::unordered_map<uint64_t, uint32_t> swapchain_exit_layouts;
        ImageSubresourceLayoutMap image_layout_first_required;
        ImageSubresourceLayoutMap image_layout_exit;
        std::vector<SecondaryCbRef> executed_secondary_cbs;
        std::vector<RecordedEventOp> event_ops;
        std::vector<RecordedQueryOp> query_ops;
        std::vector<RecordedIndirectOp> indirect_ops;
        uint64_t total_draw_vertices = 0ULL;
        uint64_t total_dispatch_workgroups = 0ULL;
        RecordedResources resources;
        uint64_t last_use_serial = 0ULL;

        void clear_recorded_metadata() noexcept {
            has_recorded_commands = false;
            valid_executable = false;
            inherited_dynamic_rendering = false;
            starts_resuming_rendering = false;
            ends_suspended_rendering = false;
            start_resume_sig = DynamicRenderingSignature{};
            end_suspend_sig = DynamicRenderingSignature{};
            inherited_render_pass_id = 0ULL;
            inherited_subpass = 0u;
            inherited_framebuffer_id = 0ULL;
            inherited_dyn_flags = 0u;
            inherited_dyn_view_mask = 0u;
            inherited_dyn_color_formats.clear();
            inherited_dyn_depth_format = 0u;
            inherited_dyn_stencil_format = 0u;
            inherited_dyn_samples = 0u;
            recorded_clears.reset();
            recorded_staging.reset();
            touched_swapchain_image_ids.clear();
            swapchain_exit_layouts.clear();
            image_layout_first_required.clear();
            image_layout_exit.clear();
            executed_secondary_cbs.clear();
            event_ops.clear();
            query_ops.clear();
            indirect_ops.clear();
            total_draw_vertices = 0ULL;
            total_dispatch_workgroups = 0ULL;
            resources.clear();
        }
    };

    struct FenceEntry {
        VkFence handle = VK_NULL_HANDLE;
        bool submitted = false;
        bool signaled = false;
        uint64_t last_use_serial = 0ULL;
    };

    struct SemaphoreEntry {
        VkSemaphore handle = VK_NULL_HANDLE;
        bool is_timeline = false;
        bool binary_signal_pending = false;
        uint64_t timeline_promised = 0ULL;
        uint64_t last_use_serial = 0ULL;

        [[nodiscard]] SemaphoreSignalState signal_state() const noexcept {
            return SemaphoreSignalState{
                .timeline = is_timeline,
                .binary_signal_pending = binary_signal_pending,
                .timeline_promised = timeline_promised,
            };
        }
    };

    static constexpr size_t kMaxParkedSubmits = 32u;

    struct ParkedSubmit {
        uint32_t opcode = 0u;
        uint64_t sync_id = 0ULL;
        uint64_t fence_id = 0ULL;
        std::vector<uint8_t> payload;
    };

    struct EventEntry {
        VkEvent handle = VK_NULL_HANDLE;
        EventSignalState signal_state;
        uint64_t last_use_serial = 0ULL;
    };

    struct QueryPoolEntry {
        static constexpr uint8_t kStateUninitialized = 0u;
        static constexpr uint8_t kStateReset = 1u;
        static constexpr uint8_t kStateWritten = 2u;

        VkQueryPool handle = VK_NULL_HANDLE;
        uint32_t query_type = 0u;
        uint32_t query_count = 0u;
        uint32_t result_count_per_query = 1u;
        std::vector<uint8_t> written_queries; // Per-query QueryPoolEntry::kState* lifecycle state
        uint64_t last_use_serial = 0ULL;
    };

    [[nodiscard]] static std::shared_ptr<VulkanResourceTable> create(VulkanHostServices services);
    ~VulkanResourceTable();

    VulkanResourceTable(const VulkanResourceTable&) = delete;
    VulkanResourceTable& operator=(const VulkanResourceTable&) = delete;
    VulkanResourceTable(VulkanResourceTable&&) = delete;
    VulkanResourceTable& operator=(VulkanResourceTable&&) = delete;

    void request_abort() noexcept {
        abort_requested_.store(true, std::memory_order_release);
    }
    void set_external_stop_flag(const std::atomic<bool>* stop_flag) noexcept {
        external_stop_flag_.store(stop_flag, std::memory_order_release);
    }
    [[nodiscard]] bool abort_requested() const noexcept {
        if (abort_requested_.load(std::memory_order_acquire)) {
            return true;
        }
        const auto* ext = external_stop_flag_.load(std::memory_order_acquire);
        return (ext != nullptr) && ext->load(std::memory_order_acquire);
    }

    void mark_protocol_violation() noexcept {
        protocol_violated_.store(true, std::memory_order_release);
    }
    [[nodiscard]] bool protocol_violated() const noexcept {
        return protocol_violated_.load(std::memory_order_acquire);
    }

    [[nodiscard]] bool is_registered() const noexcept {
        return registered_with_registry_;
    }
    [[nodiscard]] bool is_destroyed() const noexcept {
        return destroyed_.load(std::memory_order_acquire);
    }

    // Destroys all live host Vulkan handles owned by this session in strict reverse
    // dependency order and releases any pending swapchain ColorBuffer copy tickets.
    void destroy_all() noexcept;

    void track_live_handle(int32_t delta) noexcept;
    [[nodiscard]] uint32_t session_live_handles() const noexcept {
        return live_counters_ ? live_counters_->session_live_handles.load(std::memory_order_acquire) : 0u;
    }
    [[nodiscard]] const std::shared_ptr<VulkanLiveCounters>& live_counters() const noexcept {
        return live_counters_;
    }

    void note_sync_serial(uint64_t serial) noexcept {
        if (serial > last_sync_serial_) {
            last_sync_serial_ = serial;
        }
    }
    [[nodiscard]] uint64_t last_sync_serial() const noexcept { return last_sync_serial_; }

    [[nodiscard]] uint64_t completed_serial() const noexcept;
    [[nodiscard]] bool wait_until_idle(uint64_t last_use_serial, uint32_t timeout_ms = kPoolIdleWaitMs) const noexcept;
    // Waits unlocked in abortable slices until `last_use_serial` completes (fast-path no-op when
    // already idle). On timeout, marks protocol violation and returns VK_ERROR_DEVICE_LOST.
    // Caller MUST re-lookup table entries whenever this returns VK_SUCCESS after waiting.
    [[nodiscard]] VkResult wait_for_serial_unlocked(
        std::unique_lock<std::mutex>& table_lock,
        uint64_t last_use_serial,
        bool* out_waited = nullptr,
        uint32_t timeout_ms = kPoolIdleWaitMs) noexcept;
    [[nodiscard]] uint64_t max_command_pool_last_use_serial(uint64_t pool_id) const noexcept;
    [[nodiscard]] uint64_t max_descriptor_pool_last_use_serial(uint64_t pool_id) const noexcept;
    void retire_or_destroy(uint64_t last_use_serial, std::function<void()> destroy);
    size_t drain_retire_queue();
    [[nodiscard]] size_t retire_queue_size() const noexcept { return retire_queue_.size(); }

    // Table-owned deferred-destruction & parent-ref-release helpers (caller holds mutex()).
    void finalize_free_memory(uint64_t mem_id);
    void release_memory_bind_ref(uint64_t mem_id);
    void finalize_destroy_buffer(uint64_t buf_id);
    void release_buffer_view_ref(uint64_t buf_id);
    void finalize_destroy_buffer_view(uint64_t bv_id);
    void finalize_destroy_image(uint64_t image_id);
    void release_image_view_ref(uint64_t image_id);
    void finalize_destroy_image_view(uint64_t iv_id);
    void release_image_view_fb_ref(uint64_t iv_id);
    void finalize_destroy_framebuffer(uint64_t fb_id);

    void clear_command_buffers_for_pool(uint64_t pool_id) noexcept;
    void invalidate_primary_cbs_referencing(uint64_t secondary_cb_id) noexcept;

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

    [[nodiscard]] static bool is_memory_usable(const MemoryEntry* m) noexcept {
        return m != nullptr && m->handle != VK_NULL_HANDLE && !m->pending_free;
    }
    [[nodiscard]] static bool is_buffer_usable(const BufferEntry* b) noexcept {
        return b != nullptr && b->handle != VK_NULL_HANDLE && !b->pending_destroy;
    }
    [[nodiscard]] static bool is_buffer_view_usable(const BufferViewEntry* bv) noexcept {
        return bv != nullptr && bv->handle != VK_NULL_HANDLE;
    }
    [[nodiscard]] static bool is_image_usable(const ImageEntry* img) noexcept {
        return img != nullptr && img->handle != VK_NULL_HANDLE && !img->pending_destroy;
    }
    [[nodiscard]] static bool is_image_view_usable(const ImageViewEntry* iv) noexcept {
        return iv != nullptr && iv->handle != VK_NULL_HANDLE && !iv->pending_destroy;
    }

    [[nodiscard]] bool try_reserve_global_memory(uint64_t alloc_bytes, bool host_visible) noexcept;
    void release_global_memory(uint64_t alloc_bytes, bool host_visible) noexcept;
    [[nodiscard]] bool can_reserve_memory_bytes(uint64_t alloc_bytes, bool host_visible) const noexcept;
    [[nodiscard]] bool try_charge_swapchain_memory(uint64_t bytes) noexcept;
    void release_swapchain_memory(uint64_t bytes) noexcept;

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
    [[nodiscard]] uint64_t add_buffer(VulkanHandleReservation& allocation, BufferEntry entry);
    [[nodiscard]] BufferEntry* find_buffer(uint64_t id) noexcept;
    [[nodiscard]] bool erase_buffer(uint64_t id) noexcept;

    [[nodiscard]] uint64_t add_buffer_view(VulkanHandleReservation& allocation, BufferViewEntry entry);
    [[nodiscard]] BufferViewEntry* find_buffer_view(uint64_t id) noexcept;
    [[nodiscard]] bool erase_buffer_view(uint64_t id) noexcept;

    [[nodiscard]] uint64_t add_image(VulkanHandleReservation& allocation, ImageEntry entry);
    [[nodiscard]] ImageEntry* find_image(uint64_t id) noexcept;
    [[nodiscard]] bool erase_image(uint64_t id) noexcept;

    void set_transcoded_image(uint64_t image_id, TranscodedImageInfo info);
    [[nodiscard]] const TranscodedImageInfo* find_transcoded_image(uint64_t image_id) const noexcept;
    void erase_transcoded_image(uint64_t image_id) noexcept;

    void set_swapchain_binding(uint64_t image_id, SwapchainBindingInfo info);
    [[nodiscard]] const SwapchainBindingInfo* find_swapchain_binding(uint64_t image_id) const noexcept;
    [[nodiscard]] SwapchainBindingInfo* find_swapchain_binding_mut(uint64_t image_id) noexcept;
    [[nodiscard]] uint64_t swapchain_image_for_color_buffer(uint32_t angle_cb_id) const noexcept;
    [[nodiscard]] size_t swapchain_binding_count() const noexcept { return swapchain_bindings_.size(); }
    void set_swapchain_pending_ticket(uint64_t image_id, uint64_t ticket) noexcept;
    [[nodiscard]] bool erase_swapchain_binding(uint64_t image_id, SwapchainBindingInfo& out_removed) noexcept;
    [[nodiscard]] bool retire_swapchain_image(uint64_t image_id) noexcept;

    [[nodiscard]] uint64_t add_image_view(VulkanHandleReservation& allocation, ImageViewEntry entry);
    [[nodiscard]] ImageViewEntry* find_image_view(uint64_t id) noexcept;
    [[nodiscard]] bool erase_image_view(uint64_t id) noexcept;

    [[nodiscard]] uint64_t add_sampler(VulkanHandleReservation& allocation, SamplerEntry entry);
    [[nodiscard]] SamplerEntry* find_sampler(uint64_t id) noexcept;
    [[nodiscard]] bool erase_sampler(uint64_t id) noexcept;

    [[nodiscard]] uint64_t add_memory(VulkanHandleReservation& allocation, MemoryEntry entry);
    [[nodiscard]] MemoryEntry* find_memory(uint64_t id) noexcept;
    [[nodiscard]] bool erase_memory(uint64_t id) noexcept;
    [[nodiscard]] bool erase_memory_keep_quota(
        uint64_t id, uint64_t& out_alloc_bytes, bool& out_host_visible) noexcept;
    void release_detached_memory_quota(uint64_t alloc_bytes, bool host_visible) noexcept;

    [[nodiscard]] uint64_t add_shader_module(VulkanHandleReservation& allocation, ShaderModuleEntry entry);
    [[nodiscard]] ShaderModuleEntry* find_shader_module(uint64_t id) noexcept;
    [[nodiscard]] bool erase_shader_module(uint64_t id) noexcept;

    [[nodiscard]] uint64_t add_descriptor_set_layout(VulkanHandleReservation& allocation, DescriptorSetLayoutEntry entry);
    [[nodiscard]] DescriptorSetLayoutEntry* find_descriptor_set_layout(uint64_t id) noexcept;
    [[nodiscard]] bool erase_descriptor_set_layout(uint64_t id) noexcept;

    [[nodiscard]] uint64_t add_pipeline_layout(VulkanHandleReservation& allocation, PipelineLayoutEntry entry);
    [[nodiscard]] PipelineLayoutEntry* find_pipeline_layout(uint64_t id) noexcept;
    [[nodiscard]] bool erase_pipeline_layout(uint64_t id) noexcept;

    [[nodiscard]] uint64_t add_descriptor_pool(VulkanHandleReservation& allocation, DescriptorPoolEntry entry);
    [[nodiscard]] DescriptorPoolEntry* find_descriptor_pool(uint64_t id) noexcept;
    [[nodiscard]] uint32_t erase_descriptor_sets_for_pool(uint64_t pool_id) noexcept;
    [[nodiscard]] bool erase_descriptor_pool(uint64_t id) noexcept;

    [[nodiscard]] uint64_t add_descriptor_set(VulkanHandleReservation& allocation, DescriptorSetEntry entry);
    [[nodiscard]] DescriptorSetEntry* find_descriptor_set(uint64_t id) noexcept;
    [[nodiscard]] bool erase_descriptor_set(uint64_t id) noexcept;
    [[nodiscard]] size_t available_descriptor_slots() const noexcept {
        return kMaxTrackedDescriptorSlots - descriptor_slot_capacity_;
    }
    void commit_descriptor_slots(DescriptorSetEntry& set, DescriptorSlots slots) noexcept;
    [[nodiscard]] bool immutable_samplers_live(const DescriptorLayoutBindings& bindings) noexcept;

    [[nodiscard]] uint64_t add_descriptor_update_template(VulkanHandleReservation& allocation, DescriptorUpdateTemplateEntry entry);
    [[nodiscard]] DescriptorUpdateTemplateEntry* find_descriptor_update_template(uint64_t id) noexcept;
    [[nodiscard]] bool erase_descriptor_update_template(uint64_t id) noexcept;

    [[nodiscard]] uint64_t add_render_pass(VulkanHandleReservation& allocation, RenderPassEntry entry);
    [[nodiscard]] RenderPassEntry* find_render_pass(uint64_t id) noexcept;
    [[nodiscard]] bool erase_render_pass(uint64_t id) noexcept;

    [[nodiscard]] uint64_t add_framebuffer(VulkanHandleReservation& allocation, FramebufferEntry entry);
    [[nodiscard]] FramebufferEntry* find_framebuffer(uint64_t id) noexcept;
    [[nodiscard]] bool erase_framebuffer(uint64_t id) noexcept;

    [[nodiscard]] uint64_t add_pipeline(VulkanHandleReservation& allocation, PipelineEntry entry);
    [[nodiscard]] PipelineEntry* find_pipeline(uint64_t id) noexcept;
    [[nodiscard]] bool erase_pipeline(uint64_t id) noexcept;

    [[nodiscard]] uint64_t add_command_pool(VulkanHandleReservation& allocation, CommandPoolEntry entry);
    [[nodiscard]] CommandPoolEntry* find_command_pool(uint64_t id) noexcept;
    [[nodiscard]] uint32_t erase_command_buffers_for_pool(uint64_t pool_id) noexcept;
    [[nodiscard]] bool erase_command_pool(uint64_t id) noexcept;

    [[nodiscard]] uint64_t add_command_buffer(VulkanHandleReservation& allocation, CommandBufferEntry entry);
    [[nodiscard]] CommandBufferEntry* find_command_buffer(uint64_t id) noexcept;
    [[nodiscard]] bool erase_command_buffer(uint64_t id) noexcept;

    [[nodiscard]] uint64_t add_fence(VulkanHandleReservation& allocation, FenceEntry entry);
    [[nodiscard]] FenceEntry* find_fence(uint64_t id) noexcept;
    [[nodiscard]] bool erase_fence(uint64_t id) noexcept;

    [[nodiscard]] uint64_t add_semaphore(VulkanHandleReservation& allocation, SemaphoreEntry entry);
    [[nodiscard]] SemaphoreEntry* find_semaphore(uint64_t id) noexcept;
    [[nodiscard]] bool erase_semaphore(uint64_t id) noexcept;

    [[nodiscard]] std::deque<ParkedSubmit>& parked_submits() noexcept { return parked_submits_; }
    [[nodiscard]] const std::deque<ParkedSubmit>& parked_submits() const noexcept { return parked_submits_; }
    [[nodiscard]] bool has_parked_fence(uint64_t fence_id) const noexcept {
        if (fence_id == 0ULL) {
            return false;
        }
        for (const auto& p : parked_submits_) {
            if (p.fence_id == fence_id) {
                return true;
            }
        }
        return false;
    }
    void clear_parked_submits() noexcept { parked_submits_.clear(); }
    void settle_swapchain_copy(SwapchainBindingInfo& binding) noexcept;

    [[nodiscard]] uint64_t add_event(VulkanHandleReservation& allocation, EventEntry entry);
    [[nodiscard]] EventEntry* find_event(uint64_t id) noexcept;
    [[nodiscard]] bool erase_event(uint64_t id) noexcept;

    [[nodiscard]] uint64_t add_query_pool(VulkanHandleReservation& allocation, QueryPoolEntry entry);
    [[nodiscard]] QueryPoolEntry* find_query_pool(uint64_t id) noexcept;
    [[nodiscard]] bool erase_query_pool(uint64_t id) noexcept;

private:
    friend struct VulkanSessionRegistry;

    explicit VulkanResourceTable(VulkanHostServices services);
    void destroy_all_handles_internal(uint32_t drain_ms) noexcept;
    void destroy_native_handles() noexcept;

    VulkanHostServices services_;
    mutable std::mutex mutex_;
    std::atomic<bool> abort_requested_{false};
    std::atomic<const std::atomic<bool>*> external_stop_flag_{nullptr};
    bool registered_with_registry_ = false;
    std::atomic<bool> destroyed_{false};
    std::atomic<bool> protocol_violated_{false};
    std::shared_ptr<VulkanResourceTable> retained_without_device_owner_;

    uint64_t next_handle_id_ = 1ULL;
    uint64_t host_visible_memory_bytes_ = 0ULL;
    uint64_t total_memory_bytes_ = 0ULL;
    uint64_t last_sync_serial_ = 0ULL;
    std::shared_ptr<VulkanLiveCounters> live_counters_;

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
    size_t descriptor_slot_capacity_ = 0u;
    std::unordered_map<uint64_t, DescriptorUpdateTemplateEntry> descriptor_update_templates_;
    std::unordered_map<uint64_t, RenderPassEntry> render_passes_;
    std::unordered_map<uint64_t, FramebufferEntry> framebuffers_;
    std::unordered_map<uint64_t, PipelineEntry> pipelines_;
    std::unordered_map<uint64_t, CommandPoolEntry> command_pools_;
    std::unordered_map<uint64_t, CommandBufferEntry> command_buffers_;
    std::unordered_map<uint64_t, FenceEntry> fences_;
    std::unordered_map<uint64_t, SemaphoreEntry> semaphores_;
    std::deque<ParkedSubmit> parked_submits_;
    std::unordered_map<uint64_t, EventEntry> events_;
    std::unordered_map<uint64_t, QueryPoolEntry> query_pools_;
    std::unordered_map<uint64_t, TranscodedImageInfo> transcoded_images_;
    std::unordered_map<uint64_t, SwapchainBindingInfo> swapchain_bindings_;
    std::unordered_map<uint32_t, uint64_t> swapchain_cb_to_image_;

    VulkanRetireQueue retire_queue_;
    std::vector<std::function<void()>> left_for_teardown_;
    bool draining_for_teardown_ = false;
};

[[nodiscard]] BindAdmission admit_color_buffer_bind(
    const VulkanResourceTable& table,
    uint32_t angle_cb_id,
    uint32_t width,
    uint32_t height) noexcept;

} // namespace qiv::gfx

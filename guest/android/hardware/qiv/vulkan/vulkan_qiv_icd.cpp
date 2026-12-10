// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Android Vendor Vulkan 1.3 HAL ICD (/vendor/lib64/hw/vulkan.qiv.so).
// Implements hwvulkan_module_t / vk_icdGetInstanceProcAddr, full Vulkan 1.0-1.3 entrypoints,
// VK_ANDROID_native_buffer, guest shadow mmap memory coherency, and batched command replay over
// /dev/qiv_asg (flags = 1) to host VulkanBackend + VulkanWireDecoder.

#include "resource_tracker_qiv.hpp"
#include "vk_asg_transport.hpp"
#include "vk_cmd_recorder.hpp"
#include "../gl/qiv_gpu_identity.hpp"

#include <hardware/hardware.h>
#include <hardware/hwvulkan.h>
#include <log/log.h>
#include <sys/mman.h>
#include <sys/system_properties.h>
#include <vulkan/vk_android_native_buffer.h>
#include <vulkan/vk_icd.h>
#include <vulkan/vulkan.h>

#include <cutils/native_handle.h>
#include <errno.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#define QIV_VK_EXPORT __attribute__((visibility("default")))

namespace {

constexpr uint32_t kGuestVkApiVersion = VK_API_VERSION_1_3;
constexpr uint64_t kWaitSliceNs = 20ULL * 1000ULL * 1000ULL;
constexpr uint64_t kShadowChunkBytes = 4ULL * 1024ULL * 1024ULL;
using qiv::vk::kShadowPageBytes;

struct QivVkPhysicalDeviceObj;
struct QivVkInstanceObj;
struct QivVkDeviceObj;
struct QivVkCmdBufferObj;

struct QivVkPhysicalDeviceObj {
    hwvulkan_dispatch_t dispatch{};
    QivVkInstanceObj* instance = nullptr;
};

struct QivVkInstanceObj {
    hwvulkan_dispatch_t dispatch{};
    uint32_t api_version = kGuestVkApiVersion;
    bool host_vk_available = false;
    QivVkHostCapsPayload host_caps{};
    QivVkPhysicalDeviceObj phys{};
};

struct QivVkQueueObj {
    hwvulkan_dispatch_t dispatch{};
    QivVkDeviceObj* device = nullptr;
    uint32_t family_index = 0u;
    uint32_t queue_index = 0u;
};

struct GpuWritableRange {
    uint64_t resource_id = 0ULL;
    uint64_t offset = 0ULL;
    uint64_t size = 0ULL;
    bool gpu_dirty = false;
};

struct ShadowMemoryEntry {
    uint64_t mem_id = 0ULL;
    uint64_t alloc_size = 0ULL;
    uint32_t mem_type_index = 0u;
    std::mutex op_mutex;
    uint8_t* shadow_base = nullptr;
    uint8_t* mirror_base = nullptr;
    std::vector<uint8_t> page_synced;
    bool mapped = false;
    uint64_t map_offset = 0ULL;
    uint64_t map_size = 0ULL;
    std::vector<GpuWritableRange> gpu_writable_ranges;

    void release_mappings() noexcept {
        if (shadow_base != nullptr && alloc_size > 0ULL) {
            (void)::munmap(shadow_base, static_cast<size_t>(alloc_size));
            shadow_base = nullptr;
        }
        if (mirror_base != nullptr && alloc_size > 0ULL) {
            (void)::munmap(mirror_base, static_cast<size_t>(alloc_size));
            mirror_base = nullptr;
        }
        mapped = false;
    }
};

struct TrackedBufferInfo {
    uint64_t size = 0ULL;
    uint32_t usage = 0u;
    uint64_t bound_mem_id = 0ULL;
    uint64_t bound_offset = 0ULL;
};

struct TrackedImageInfo {
    uint32_t format = 0u;
    uint32_t tiling = 0u;
    uint32_t usage = 0u;
    VkExtent3D extent{1u, 1u, 1u};
    bool is_swapchain = false;
    uint64_t bound_mem_id = 0ULL;
    uint64_t bound_offset = 0ULL;
};

struct QivVkDeviceObj {
    hwvulkan_dispatch_t dispatch{};
    QivVkPhysicalDeviceObj* phys = nullptr;
    QivVkQueueObj queue{};
    qiv::vk::QivVkConnection conn;
    qiv::vk::QivVkResourceTracker tracker;
    qiv::vk::GuestPrivateDataStore private_data;
    std::atomic<uint64_t> next_sync_id{1ULL};
    std::atomic<uint64_t> next_pcache_id{1ULL};

    std::mutex wait_idle_mutex;
    uint64_t wait_idle_fence_id = 0ULL;

    std::mutex state_mutex;
    std::unordered_set<QivVkCmdBufferObj*> live_cmd_buffers;
    std::unordered_map<uint64_t, std::shared_ptr<ShadowMemoryEntry>> memories;
    std::unordered_map<uint64_t, TrackedBufferInfo> buffers;
    std::unordered_map<uint64_t, TrackedImageInfo> images;
    std::unordered_set<uint64_t> swapchain_images;
    std::unordered_set<uint64_t> pipeline_caches;
    std::unordered_map<uint64_t, std::unordered_set<uint32_t>> dsl_immutable_samplers;
    std::unordered_map<uint64_t, uint64_t> descriptor_set_to_dsl;
    std::unordered_map<uint64_t, std::unordered_set<uint64_t>> descriptor_pool_to_sets;
    std::unordered_map<uint64_t, std::vector<qiv::gfx::vk_wire::WireDescriptorUpdateTemplateEntry>>
        descriptor_templates;
};

struct QivVkCmdBufferObj {
    hwvulkan_dispatch_t dispatch{};
    QivVkDeviceObj* device = nullptr;
    uint64_t host_cb_id = 0ULL;
    uint64_t pool_id = 0ULL;
    VkCommandBufferLevel level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    qiv::vk::QivVkCmdRecorder recorder;
};

template <typename HandleT>
[[nodiscard]] inline uint64_t to_wire_id(HandleT h) noexcept {
    if (h == VK_NULL_HANDLE) {
        return 0ULL;
    }
    return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(h));
}

template <typename HandleT>
[[nodiscard]] inline HandleT from_wire_id(uint64_t id) noexcept {
    return reinterpret_cast<HandleT>(static_cast<uintptr_t>(id));
}

[[nodiscard]] uint64_t resolve_cmd_buf_id(VkCommandBuffer cb) noexcept {
    const auto* obj = reinterpret_cast<const QivVkCmdBufferObj*>(cb);
    return (obj != nullptr) ? obj->host_cb_id : 0ULL;
}

template <typename StructT>
[[nodiscard]] const StructT* find_pnext(const void* pNext, VkStructureType sType) noexcept {
    for (const auto* cur = static_cast<const VkBaseInStructure*>(pNext);
         cur != nullptr;
         cur = cur->pNext) {
        if (cur->sType == sType) {
            return reinterpret_cast<const StructT*>(cur);
        }
    }
    return nullptr;
}

[[nodiscard]] inline bool is_etc2_eac_format(VkFormat fmt) noexcept {
    return fmt >= VK_FORMAT_ETC2_R8G8B8_UNORM_BLOCK && fmt <= VK_FORMAT_EAC_R11G11_SNORM_BLOCK;
}

[[nodiscard]] inline bool is_astc_ldr_format(VkFormat fmt) noexcept {
    return fmt >= VK_FORMAT_ASTC_4x4_UNORM_BLOCK && fmt <= VK_FORMAT_ASTC_12x12_SRGB_BLOCK;
}

[[nodiscard]] inline bool is_bc_format(VkFormat fmt) noexcept {
    return fmt >= VK_FORMAT_BC1_RGB_UNORM_BLOCK && fmt <= VK_FORMAT_BC7_SRGB_BLOCK;
}

template <typename WriteFn, typename ParseFn>
[[nodiscard]] VkResult wire_transact(
    QivVkDeviceObj* dev,
    uint32_t opcode,
    WriteFn&& write_fn,
    ParseFn&& parse_fn) {
    if (dev == nullptr) {
        return VK_ERROR_DEVICE_LOST;
    }
    qiv::gfx::VkWireWriter w;
    if (!write_fn(w)) {
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    const uint64_t sync_id = dev->next_sync_id.fetch_add(1ULL, std::memory_order_relaxed);
    const std::vector<uint8_t> pkt = w.finish_packet(opcode, sync_id);
    if (pkt.empty()) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    QivVkReplyHeader rhdr{};
    std::vector<uint8_t> payload;
    if (!dev->conn.transact(pkt, rhdr, payload)) {
        return VK_ERROR_DEVICE_LOST;
    }
    const VkResult vres = static_cast<VkResult>(rhdr.vk_result);
    qiv::gfx::VkWireReader rr(payload);
    if (!parse_fn(vres, rr)) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    return vres;
}

template <typename WriteFn>
[[nodiscard]] VkResult wire_status(QivVkDeviceObj* dev, uint32_t opcode, WriteFn&& write_fn) {
    return wire_transact(
        dev,
        opcode,
        std::forward<WriteFn>(write_fn),
        [](VkResult /*vres*/, qiv::gfx::VkWireReader& rr) { return rr.at_end(); });
}

template <typename HandleT>
void wire_destroy_id(QivVkDeviceObj* dev, uint32_t opcode, HandleT handle) {
    if (dev == nullptr || handle == VK_NULL_HANDLE) {
        return;
    }
    const uint64_t id = to_wire_id(handle);
    (void)wire_status(dev, opcode, [id](qiv::gfx::VkWireWriter& w) { return w.write_pod(id); });
}

template <typename CreateFn, typename ParseIdFn>
[[nodiscard]] VkResult wire_create_handle(
    QivVkDeviceObj* dev,
    uint32_t opcode,
    CreateFn&& write_fn,
    ParseIdFn&& on_id) {
    uint64_t id = 0ULL;
    const VkResult res = wire_transact(
        dev,
        opcode,
        std::forward<CreateFn>(write_fn),
        [&id](VkResult vres, qiv::gfx::VkWireReader& rr) {
            if (vres != VK_SUCCESS) {
                return true;
            }
            return rr.read_pod(id) && rr.at_end() && id != 0ULL;
        });
    if (res == VK_SUCCESS) {
        on_id(id);
    }
    return res;
}

[[nodiscard]] bool unpack_android_gralloc_handle(
    const VkNativeBufferANDROID* nb,
    uint32_t& out_host_cb) noexcept {
    out_host_cb = 0u;
    if (nb == nullptr || nb->handle == nullptr) {
        return false;
    }
    const native_handle_t* raw = nb->handle;
    if (raw->numInts != QIV_GRALLOC_HANDLE_NUM_INTS ||
        (raw->numFds != 0 && raw->numFds != 1)) {
        return false;
    }
    QivGrallocHandle qh{};
    qh.version = raw->version;
    qh.num_fds = raw->numFds;
    qh.num_ints = raw->numInts;
    qh.shadow_fd = (raw->numFds == 1) ? raw->data[0] : -1;
    std::memcpy(
        &qh.magic,
        &raw->data[raw->numFds],
        static_cast<size_t>(raw->numInts) * sizeof(uint32_t));
    if (const auto resolved = qiv::vk::resolve_gralloc_host_handle(&qh); resolved.has_value()) {
        out_host_cb = *resolved;
        return true;
    }
    return false;
}

[[nodiscard]] uint32_t descriptor_payload_kind(VkDescriptorType t) noexcept {
    switch (t) {
        case VK_DESCRIPTOR_TYPE_SAMPLER:
        case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER:
        case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
        case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
        case VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT:
            return 0u;
        case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
        case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
        case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC:
        case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC:
            return 1u;
        case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
        case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER:
            return 2u;
        case VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK:
            return 3u;
        default:
            return UINT32_MAX;
    }
}

[[nodiscard]] qiv::gfx::vk_wire::WireDescriptorImageInfo sanitize_descriptor_image_info(
    const VkDescriptorImageInfo& img,
    uint32_t descriptor_type,
    bool has_immutable_sampler) noexcept {
    qiv::gfx::vk_wire::WireDescriptorImageInfo wi{};
    wi.image_layout = static_cast<uint32_t>(img.imageLayout);
    switch (descriptor_type) {
        case VK_DESCRIPTOR_TYPE_SAMPLER:
            wi.sampler_id = has_immutable_sampler ? 0ULL : to_wire_id(img.sampler);
            wi.image_view_id = 0ULL;
            break;
        case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER:
            wi.sampler_id = has_immutable_sampler ? 0ULL : to_wire_id(img.sampler);
            wi.image_view_id = to_wire_id(img.imageView);
            break;
        default:
            wi.sampler_id = 0ULL;
            wi.image_view_id = to_wire_id(img.imageView);
            break;
    }
    return wi;
}

[[nodiscard]] bool is_gpu_writable_buffer_usage(uint32_t usage) noexcept {
    return (usage & (VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                     VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                     VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT)) != 0u;
}

[[nodiscard]] bool is_gpu_writable_image_usage(uint32_t usage, uint32_t tiling) noexcept {
    if (tiling != static_cast<uint32_t>(VK_IMAGE_TILING_LINEAR)) {
        return false;
    }
    return (usage & (VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                     VK_IMAGE_USAGE_STORAGE_BIT |
                     VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                     VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)) != 0u;
}

[[nodiscard]] std::shared_ptr<ShadowMemoryEntry> lookup_memory(
    QivVkDeviceObj* dev,
    VkDeviceMemory mem) {
    if (dev == nullptr || mem == VK_NULL_HANDLE) {
        return {};
    }
    const uint64_t id = to_wire_id(mem);
    std::lock_guard lock(dev->state_mutex);
    const auto it = dev->memories.find(id);
    return (it != dev->memories.end()) ? it->second : std::shared_ptr<ShadowMemoryEntry>{};
}

[[nodiscard]] VkResult upload_shadow_span_chunked(
    QivVkDeviceObj* dev,
    ShadowMemoryEntry& mem,
    uint64_t offset,
    uint64_t size) {
    if (size == 0ULL || mem.shadow_base == nullptr) {
        return VK_SUCCESS;
    }
    uint64_t sent = 0ULL;
    while (sent < size) {
        const uint64_t chunk_off = offset + sent;
        const uint64_t chunk_len = std::min<uint64_t>(size - sent, kShadowChunkBytes);
        const VkResult res = wire_status(
            dev,
            QIV_VK_OP_QIV_MEMORY_UPLOAD,
            [&](qiv::gfx::VkWireWriter& w) {
                return w.write_pod<uint64_t>(mem.mem_id) &&
                       w.write_pod<uint64_t>(chunk_off) &&
                       w.write_bytes(mem.shadow_base + chunk_off, static_cast<size_t>(chunk_len));
            });
        if (res != VK_SUCCESS) {
            return res;
        }
        if (mem.mirror_base != nullptr) {
            std::memcpy(
                mem.mirror_base + chunk_off,
                mem.shadow_base + chunk_off,
                static_cast<size_t>(chunk_len));
        }
        sent += chunk_len;
    }

    if (!mem.page_synced.empty()) {
        const uint64_t end = offset + size;
        const uint64_t p_first = offset / kShadowPageBytes;
        const uint64_t p_last = (end - 1ULL) / kShadowPageBytes;
        for (uint64_t p = p_first; p <= p_last && p < mem.page_synced.size(); ++p) {
            const uint64_t p_start = p * kShadowPageBytes;
            const uint64_t p_end = std::min<uint64_t>(mem.alloc_size, p_start + kShadowPageBytes);
            if (offset <= p_start && end >= p_end) {
                mem.page_synced[static_cast<size_t>(p)] = 1u;
            }
        }
    }
    return VK_SUCCESS;
}

[[nodiscard]] VkResult sync_shadow_upload_locked(
    QivVkDeviceObj* dev,
    ShadowMemoryEntry& mem,
    uint64_t offset,
    uint64_t size,
    bool force_full) {
    if (mem.mem_type_index != 1u || mem.shadow_base == nullptr || size == 0ULL ||
        offset >= mem.alloc_size) {
        return VK_SUCCESS;
    }
    std::vector<qiv::vk::ShadowRangeState> gpu_ranges;
    gpu_ranges.reserve(mem.gpu_writable_ranges.size());
    for (const auto& r : mem.gpu_writable_ranges) {
        gpu_ranges.push_back({r.offset, r.size, r.gpu_dirty});
    }
    const auto dirty_spans = qiv::vk::collect_shadow_dirty_spans(
        mem.shadow_base,
        mem.mirror_base,
        mem.alloc_size,
        mem.page_synced,
        offset,
        size,
        force_full,
        gpu_ranges);
    for (const auto& sp : dirty_spans) {
        const VkResult up_res = upload_shadow_span_chunked(dev, mem, sp.offset, sp.size);
        if (up_res != VK_SUCCESS) {
            return up_res;
        }
    }
    return VK_SUCCESS;
}

[[nodiscard]] VkResult download_shadow_span_chunked(
    QivVkDeviceObj* dev,
    ShadowMemoryEntry& mem,
    uint64_t offset,
    uint64_t size,
    bool overwrite_cpu_dirty) {
    if (mem.mem_type_index != 1u || mem.shadow_base == nullptr || size == 0ULL ||
        offset >= mem.alloc_size) {
        return VK_SUCCESS;
    }
    const uint64_t clamped_end = offset + std::min<uint64_t>(size, mem.alloc_size - offset);
    if (offset >= clamped_end) {
        return VK_SUCCESS;
    }
    const uint64_t total = clamped_end - offset;
    uint64_t recvd = 0ULL;
    while (recvd < total) {
        const uint64_t chunk_off = offset + recvd;
        const uint64_t chunk_len = std::min<uint64_t>(total - recvd, kShadowChunkBytes);
        const VkResult res = wire_transact(
            dev,
            QIV_VK_OP_QIV_MEMORY_DOWNLOAD,
            [&](qiv::gfx::VkWireWriter& w) {
                return w.write_pod<uint64_t>(mem.mem_id) &&
                       w.write_pod<uint64_t>(chunk_off) &&
                       w.write_pod<uint64_t>(chunk_len);
            },
            [&](VkResult vres, qiv::gfx::VkWireReader& rr) {
                if (vres != VK_SUCCESS) {
                    return true;
                }
                std::span<const uint8_t> data;
                if (!rr.read_bytes(data, static_cast<size_t>(chunk_len)) || !rr.at_end() ||
                    data.size() != static_cast<size_t>(chunk_len)) {
                    return false;
                }
                qiv::vk::apply_shadow_download_bytes(
                    mem.shadow_base,
                    mem.mirror_base,
                    chunk_off,
                    data.data(),
                    data.size(),
                    overwrite_cpu_dirty);
                return true;
            });
        if (res != VK_SUCCESS) {
            return res;
        }
        recvd += chunk_len;
    }

    if (!mem.page_synced.empty()) {
        const uint64_t p_first = offset / kShadowPageBytes;
        const uint64_t p_last = (clamped_end - 1ULL) / kShadowPageBytes;
        for (uint64_t p = p_first; p <= p_last && p < mem.page_synced.size(); ++p) {
            const uint64_t p_start = p * kShadowPageBytes;
            const uint64_t p_end = std::min<uint64_t>(mem.alloc_size, p_start + kShadowPageBytes);
            if (offset <= p_start && clamped_end >= p_end) {
                mem.page_synced[static_cast<size_t>(p)] = 1u;
            }
        }
    }
    return VK_SUCCESS;
}

[[nodiscard]] std::vector<std::shared_ptr<ShadowMemoryEntry>> snapshot_memories(QivVkDeviceObj* dev) {
    std::vector<std::shared_ptr<ShadowMemoryEntry>> list;
    std::lock_guard lock(dev->state_mutex);
    list.reserve(dev->memories.size());
    for (const auto& kv : dev->memories) {
        if (kv.second != nullptr && kv.second->mem_type_index == 1u) {
            list.push_back(kv.second);
        }
    }
    return list;
}

[[nodiscard]] VkResult sync_mapped_memory_before_submit(
    QivVkDeviceObj* dev,
    bool has_cmd_buffers) {
    const auto list = snapshot_memories(dev);
    for (const auto& mem : list) {
        std::lock_guard mlock(mem->op_mutex);
        if (mem->mapped && mem->map_size > 0ULL) {
            const VkResult res = sync_shadow_upload_locked(
                dev, *mem, mem->map_offset, mem->map_size, /*force_full=*/false);
            if (res != VK_SUCCESS) {
                return res;
            }
        }
        if (has_cmd_buffers) {
            for (auto& r : mem->gpu_writable_ranges) {
                r.gpu_dirty = true;
            }
        }
    }
    return VK_SUCCESS;
}

void sync_mapped_memory_after_gpu_wait(QivVkDeviceObj* dev) {
    const auto list = snapshot_memories(dev);
    for (const auto& mem : list) {
        std::lock_guard mlock(mem->op_mutex);
        if (!mem->mapped || mem->shadow_base == nullptr || mem->map_size == 0ULL) {
            continue;
        }
        const uint64_t map_end = mem->map_offset + mem->map_size;
        for (auto& r : mem->gpu_writable_ranges) {
            if (!r.gpu_dirty || r.size == 0ULL) {
                continue;
            }
            const uint64_t lo = std::max<uint64_t>(mem->map_offset, r.offset);
            const uint64_t hi = std::min<uint64_t>(map_end, r.offset + r.size);
            if (lo < hi) {
                (void)download_shadow_span_chunked(
                    dev, *mem, lo, hi - lo, /*overwrite_cpu_dirty=*/false);
                if (mem->map_offset <= r.offset && map_end >= r.offset + r.size) {
                    r.gpu_dirty = false;
                }
            }
        }
    }
}

[[nodiscard]] VkResult wait_fences_impl(
    QivVkDeviceObj* dev,
    const std::vector<uint64_t>& fence_ids,
    uint32_t wait_all,
    uint64_t timeout_ns) {
    if (dev == nullptr || fence_ids.empty()) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    auto call_wire = [&](uint64_t slice_ns) -> VkResult {
        return wire_status(
            dev,
            QIV_VK_OP_vkWaitForFences,
            [&](qiv::gfx::VkWireWriter& w) {
                return w.write_array<uint64_t>(fence_ids) &&
                       w.write_pod<uint32_t>(wait_all) &&
                       w.write_pod<uint64_t>(slice_ns);
            });
    };

    if (timeout_ns == 0ULL) {
        const VkResult r = call_wire(0ULL);
        if (r == VK_SUCCESS) {
            sync_mapped_memory_after_gpu_wait(dev);
        }
        return r;
    }

    const bool infinite = (timeout_ns == std::numeric_limits<uint64_t>::max());
    const auto start = std::chrono::steady_clock::now();
    for (;;) {
        uint64_t slice = kWaitSliceNs;
        if (!infinite) {
            const auto now = std::chrono::steady_clock::now();
            const uint64_t elapsed = (now > start)
                ? static_cast<uint64_t>(
                      std::chrono::duration_cast<std::chrono::nanoseconds>(now - start).count())
                : 0ULL;
            if (elapsed >= timeout_ns) {
                return VK_TIMEOUT;
            }
            slice = std::min<uint64_t>(slice, timeout_ns - elapsed);
        }
        const VkResult res = call_wire(slice);
        if (res != VK_TIMEOUT) {
            if (res == VK_SUCCESS) {
                sync_mapped_memory_after_gpu_wait(dev);
            }
            return res;
        }
    }
}

// Android libvulkan loader provides VK_KHR_surface / VK_KHR_android_surface / VK_KHR_swapchain.
constexpr VkExtensionProperties kInstanceExtensions[] = {
    {VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME, 2u},
    {VK_KHR_EXTERNAL_MEMORY_CAPABILITIES_EXTENSION_NAME, 1u},
    {VK_KHR_EXTERNAL_SEMAPHORE_CAPABILITIES_EXTENSION_NAME, 1u},
    {VK_KHR_EXTERNAL_FENCE_CAPABILITIES_EXTENSION_NAME, 1u},
    {VK_KHR_DEVICE_GROUP_CREATION_EXTENSION_NAME, 1u},
};

void compute_format_properties(
    const QivVkHostCapsPayload& hc,
    VkFormat format,
    VkFormatFeatureFlags2& out_linear,
    VkFormatFeatureFlags2& out_optimal,
    VkFormatFeatureFlags2& out_buffer) noexcept {
    out_linear = 0ULL;
    out_optimal = 0ULL;
    out_buffer = 0ULL;

    constexpr VkFormatFeatureFlags2 kSampled =
        VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_BIT |
        VK_FORMAT_FEATURE_2_TRANSFER_SRC_BIT |
        VK_FORMAT_FEATURE_2_TRANSFER_DST_BIT;
    constexpr VkFormatFeatureFlags2 kSampledLinear =
        kSampled | VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_FILTER_LINEAR_BIT |
        VK_FORMAT_FEATURE_2_BLIT_SRC_BIT;
    constexpr VkFormatFeatureFlags2 kColorUnorm =
        kSampledLinear |
        VK_FORMAT_FEATURE_2_COLOR_ATTACHMENT_BIT |
        VK_FORMAT_FEATURE_2_COLOR_ATTACHMENT_BLEND_BIT |
        VK_FORMAT_FEATURE_2_BLIT_DST_BIT;
    constexpr VkFormatFeatureFlags2 kStorageFlag = VK_FORMAT_FEATURE_2_STORAGE_IMAGE_BIT;
    constexpr VkFormatFeatureFlags2 kTexelBuf =
        VK_FORMAT_FEATURE_2_UNIFORM_TEXEL_BUFFER_BIT |
        VK_FORMAT_FEATURE_2_STORAGE_TEXEL_BUFFER_BIT |
        VK_FORMAT_FEATURE_2_VERTEX_BUFFER_BIT;

    switch (format) {
        case VK_FORMAT_R8G8B8A8_UNORM:
        case VK_FORMAT_B8G8R8A8_UNORM:
        case VK_FORMAT_R16G16B16A16_UNORM:
        case VK_FORMAT_R16G16B16A16_SFLOAT:
            out_optimal = kColorUnorm | kStorageFlag;
            out_linear = kSampledLinear;
            out_buffer = kTexelBuf;
            break;
        case VK_FORMAT_R8G8B8A8_SRGB:
        case VK_FORMAT_B8G8R8A8_SRGB:
            out_optimal = kColorUnorm;
            out_linear = kSampledLinear;
            break;
        case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
        case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
        case VK_FORMAT_R5G6B5_UNORM_PACK16:
        case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
            out_optimal = kColorUnorm;
            out_linear = kSampledLinear;
            break;
        case VK_FORMAT_R8_UNORM:
        case VK_FORMAT_R8G8_UNORM:
        case VK_FORMAT_R16_UNORM:
        case VK_FORMAT_R16G16_UNORM:
        case VK_FORMAT_R16_SFLOAT:
        case VK_FORMAT_R16G16_SFLOAT:
            out_optimal = kColorUnorm | kStorageFlag;
            out_linear = kSampledLinear;
            out_buffer = kTexelBuf;
            break;
        case VK_FORMAT_R32_SFLOAT:
        case VK_FORMAT_R32G32_SFLOAT:
        case VK_FORMAT_R32G32B32A32_SFLOAT:
            out_optimal = kColorUnorm | kStorageFlag;
            out_linear = kSampledLinear;
            out_buffer = kTexelBuf;
            break;
        case VK_FORMAT_R8_SNORM:
        case VK_FORMAT_R8G8_SNORM:
        case VK_FORMAT_R8G8B8A8_SNORM:
            out_optimal = kSampledLinear | kStorageFlag;
            out_linear = kSampledLinear;
            out_buffer = VK_FORMAT_FEATURE_2_UNIFORM_TEXEL_BUFFER_BIT |
                         VK_FORMAT_FEATURE_2_VERTEX_BUFFER_BIT;
            break;
        case VK_FORMAT_R8_UINT:
        case VK_FORMAT_R8_SINT:
        case VK_FORMAT_R8G8_UINT:
        case VK_FORMAT_R8G8_SINT:
        case VK_FORMAT_R8G8B8A8_UINT:
        case VK_FORMAT_R8G8B8A8_SINT:
        case VK_FORMAT_R16_UINT:
        case VK_FORMAT_R16_SINT:
        case VK_FORMAT_R16G16_UINT:
        case VK_FORMAT_R16G16_SINT:
        case VK_FORMAT_R16G16B16A16_UINT:
        case VK_FORMAT_R16G16B16A16_SINT:
        case VK_FORMAT_R32_UINT:
        case VK_FORMAT_R32_SINT:
        case VK_FORMAT_R32G32_UINT:
        case VK_FORMAT_R32G32_SINT:
        case VK_FORMAT_R32G32B32A32_UINT:
        case VK_FORMAT_R32G32B32A32_SINT:
            out_optimal = kSampled | VK_FORMAT_FEATURE_2_COLOR_ATTACHMENT_BIT |
                          kStorageFlag | VK_FORMAT_FEATURE_2_BLIT_SRC_BIT |
                          VK_FORMAT_FEATURE_2_BLIT_DST_BIT;
            out_linear = kSampled;
            out_buffer = kTexelBuf;
            break;
        case VK_FORMAT_R32G32B32_SFLOAT:
        case VK_FORMAT_R32G32B32_UINT:
        case VK_FORMAT_R32G32B32_SINT:
            out_buffer = VK_FORMAT_FEATURE_2_VERTEX_BUFFER_BIT;
            break;
        case VK_FORMAT_D16_UNORM:
        case VK_FORMAT_D32_SFLOAT:
            out_optimal = kSampled | VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_FILTER_LINEAR_BIT |
                          VK_FORMAT_FEATURE_2_DEPTH_STENCIL_ATTACHMENT_BIT |
                          VK_FORMAT_FEATURE_2_BLIT_SRC_BIT |
                          VK_FORMAT_FEATURE_2_BLIT_DST_BIT;
            break;
        case VK_FORMAT_X8_D24_UNORM_PACK32:
        case VK_FORMAT_S8_UINT:
        case VK_FORMAT_D24_UNORM_S8_UINT:
        case VK_FORMAT_D32_SFLOAT_S8_UINT:
            out_optimal = kSampled |
                          VK_FORMAT_FEATURE_2_DEPTH_STENCIL_ATTACHMENT_BIT |
                          VK_FORMAT_FEATURE_2_BLIT_SRC_BIT |
                          VK_FORMAT_FEATURE_2_BLIT_DST_BIT;
            break;
        default:
            if (is_bc_format(format)) {
                if ((hc.feature_bits & qiv::gfx::kVkFeatTextureCompressionBC) != 0ULL) {
                    out_optimal = kSampledLinear;
                }
            } else if (is_etc2_eac_format(format)) {
                if ((hc.feature_bits & qiv::gfx::kVkFeatTextureCompressionETC2) != 0ULL ||
                    (hc.ext_bits &
                     (qiv::gfx::kVkExtNativeETC2 | qiv::gfx::kVkExtTranscodeETC2)) != 0ULL) {
                    out_optimal = kSampledLinear;
                }
            } else if (is_astc_ldr_format(format)) {
                if ((hc.feature_bits & qiv::gfx::kVkFeatTextureCompressionASTC_LDR) != 0ULL ||
                    (hc.ext_bits &
                     (qiv::gfx::kVkExtNativeASTC_LDR | qiv::gfx::kVkExtTranscodeASTC_LDR)) != 0ULL) {
                    out_optimal = kSampledLinear;
                }
            }
            break;
    }
}

[[nodiscard]] const QivVkHostCapsPayload& caps_for_phys(VkPhysicalDevice physicalDevice) noexcept {
    static constexpr QivVkHostCapsPayload kEmptyCaps{};
    const auto* phys = reinterpret_cast<const QivVkPhysicalDeviceObj*>(physicalDevice);
    if (phys == nullptr || phys->instance == nullptr || !phys->instance->host_vk_available) {
        return kEmptyCaps;
    }
    return phys->instance->host_caps;
}

void fill_driver_properties(
    uint32_t vendor_id,
    uint32_t api_version,
    VkDriverId& out_driver_id,
    char (&out_name)[VK_MAX_DRIVER_NAME_SIZE],
    char (&out_info)[VK_MAX_DRIVER_INFO_SIZE],
    VkConformanceVersion& out_conformance) noexcept {
    const bool is_qualcomm = (vendor_id == 0x5143u);
    out_driver_id = is_qualcomm ? VK_DRIVER_ID_QUALCOMM_PROPRIETARY : VK_DRIVER_ID_GOOGLE_SWIFTSHADER;
    std::memset(out_name, 0, VK_MAX_DRIVER_NAME_SIZE);
    std::memset(out_info, 0, VK_MAX_DRIVER_INFO_SIZE);
    std::snprintf(
        out_name,
        VK_MAX_DRIVER_NAME_SIZE,
        "%s",
        is_qualcomm ? "Qualcomm Technologies Inc. Adreno Vulkan Driver"
                    : "QivPlayer Virtual Vulkan Driver");
    std::snprintf(out_info, VK_MAX_DRIVER_INFO_SIZE, "%s", "QivPlayer Paravirtual ICD");
    out_conformance = {
        static_cast<uint8_t>(VK_API_VERSION_MAJOR(api_version)),
        static_cast<uint8_t>(VK_API_VERSION_MINOR(api_version)),
        0u,
        0u,
    };
}

// =========================================================================
// Global, Instance & PhysicalDevice Entrypoints
// =========================================================================

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkEnumerateInstanceVersion(uint32_t* pApiVersion) {
    if (pApiVersion == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    *pApiVersion = kGuestVkApiVersion;
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkEnumerateInstanceExtensionProperties(
    const char* pLayerName,
    uint32_t* pPropertyCount,
    VkExtensionProperties* pProperties) {
    if (pPropertyCount == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (pLayerName != nullptr) {
        *pPropertyCount = 0u;
        return VK_SUCCESS;
    }
    constexpr uint32_t kCount = sizeof(kInstanceExtensions) / sizeof(kInstanceExtensions[0]);
    if (pProperties == nullptr) {
        *pPropertyCount = kCount;
        return VK_SUCCESS;
    }
    const uint32_t copy_n = (*pPropertyCount < kCount) ? *pPropertyCount : kCount;
    std::memcpy(pProperties, kInstanceExtensions, copy_n * sizeof(VkExtensionProperties));
    *pPropertyCount = copy_n;
    return (copy_n < kCount) ? VK_INCOMPLETE : VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkEnumerateInstanceLayerProperties(
    uint32_t* pPropertyCount,
    VkLayerProperties* /*pProperties*/) {
    if (pPropertyCount == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    *pPropertyCount = 0u;
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkCreateInstance(
    const VkInstanceCreateInfo* pCreateInfo,
    const VkAllocationCallbacks* /*pAllocator*/,
    VkInstance* pInstance) {
    if (pInstance == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    auto* obj = new (std::nothrow) QivVkInstanceObj{};
    if (obj == nullptr) {
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    obj->dispatch.magic = HWVULKAN_DISPATCH_MAGIC;
    obj->api_version = (pCreateInfo != nullptr && pCreateInfo->pApplicationInfo != nullptr &&
                        pCreateInfo->pApplicationInfo->apiVersion != 0u)
                           ? std::min<uint32_t>(pCreateInfo->pApplicationInfo->apiVersion, kGuestVkApiVersion)
                           : kGuestVkApiVersion;
    obj->phys.dispatch.magic = HWVULKAN_DISPATCH_MAGIC;
    obj->phys.instance = obj;

    // Probe host VulkanBackend once on vkCreateInstance; if host is running ANGLE/software
    // (host_error == ENOTSUP), succeed with host_vk_available = false so enumeration yields 0 GPUs.
    qiv::vk::QivVkConnection probe_conn;
    if (probe_conn.open_and_connect(qiv::vk::QivVkConnection::kAsgFlagVulkanStream)) {
        qiv::gfx::VkWireWriter w;
        const auto pkt = w.finish_packet(QIV_VK_OP_QIV_QUERY_HOST_CAPS, 1ULL);
        QivVkReplyHeader rhdr{};
        std::vector<uint8_t> payload;
        if (!pkt.empty() && probe_conn.transact(pkt, rhdr, payload) &&
            rhdr.vk_result == VK_SUCCESS) {
            qiv::gfx::VkWireReader rr(payload);
            QivVkHostCapsPayload caps{};
            if (rr.read_pod(caps) && rr.at_end() && qiv::vk::has_usable_host_vulkan(caps)) {
                obj->host_caps = caps;
                obj->host_vk_available = true;
            }
        }
        probe_conn.close();
    }

    if (!obj->host_vk_available) {
        ALOGI("vulkan.qiv: host Vulkan backend unavailable; reporting 0 physical devices");
    }

    *pInstance = reinterpret_cast<VkInstance>(obj);
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL qiv_vkDestroyInstance(
    VkInstance instance,
    const VkAllocationCallbacks* /*pAllocator*/) {
    delete reinterpret_cast<QivVkInstanceObj*>(instance);
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkEnumeratePhysicalDevices(
    VkInstance instance,
    uint32_t* pPhysicalDeviceCount,
    VkPhysicalDevice* pPhysicalDevices) {
    auto* inst = reinterpret_cast<QivVkInstanceObj*>(instance);
    if (inst == nullptr || pPhysicalDeviceCount == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (!inst->host_vk_available) {
        *pPhysicalDeviceCount = 0u;
        return VK_SUCCESS;
    }
    if (pPhysicalDevices == nullptr) {
        *pPhysicalDeviceCount = 1u;
        return VK_SUCCESS;
    }
    if (*pPhysicalDeviceCount == 0u) {
        return VK_INCOMPLETE;
    }
    pPhysicalDevices[0] = reinterpret_cast<VkPhysicalDevice>(&inst->phys);
    *pPhysicalDeviceCount = 1u;
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkEnumeratePhysicalDeviceGroups(
    VkInstance instance,
    uint32_t* pPhysicalDeviceGroupCount,
    VkPhysicalDeviceGroupProperties* pPhysicalDeviceGroupProperties) {
    auto* inst = reinterpret_cast<QivVkInstanceObj*>(instance);
    if (inst == nullptr || pPhysicalDeviceGroupCount == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (!inst->host_vk_available) {
        *pPhysicalDeviceGroupCount = 0u;
        return VK_SUCCESS;
    }
    if (pPhysicalDeviceGroupProperties == nullptr) {
        *pPhysicalDeviceGroupCount = 1u;
        return VK_SUCCESS;
    }
    if (*pPhysicalDeviceGroupCount == 0u) {
        return VK_INCOMPLETE;
    }
    std::memset(&pPhysicalDeviceGroupProperties[0], 0, sizeof(VkPhysicalDeviceGroupProperties));
    pPhysicalDeviceGroupProperties[0].sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GROUP_PROPERTIES;
    pPhysicalDeviceGroupProperties[0].physicalDeviceCount = 1u;
    pPhysicalDeviceGroupProperties[0].physicalDevices[0] = reinterpret_cast<VkPhysicalDevice>(&inst->phys);
    pPhysicalDeviceGroupProperties[0].subsetAllocation = VK_FALSE;
    *pPhysicalDeviceGroupCount = 1u;
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL qiv_vkGetPhysicalDeviceProperties(
    VkPhysicalDevice physicalDevice,
    VkPhysicalDeviceProperties* pProperties) {
    if (pProperties == nullptr) {
        return;
    }
    std::memset(pProperties, 0, sizeof(*pProperties));
    const auto def_caps = qiv::vk::default_qiv_vk_caps();
    const auto& hc = caps_for_phys(physicalDevice);

    pProperties->apiVersion = (hc.api_version != 0u)
                                  ? std::min<uint32_t>(hc.api_version, kGuestVkApiVersion)
                                  : def_caps.api_version;
    pProperties->driverVersion = def_caps.driver_version;
    pProperties->vendorID = def_caps.vendor_id;
    pProperties->deviceID = def_caps.device_id;
    pProperties->deviceType = VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU;
    std::snprintf(
        pProperties->deviceName,
        VK_MAX_PHYSICAL_DEVICE_NAME_SIZE,
        "%s",
        "QivPlayer Virtual Vulkan 1.3 GPU");

    auto read_gpu_prop = [](const char* vendor_prop, const char* boot_prop) -> std::string {
        char buf[PROP_VALUE_MAX]{};
        if (__system_property_get(vendor_prop, buf) > 0 && buf[0] != '\0') {
            return qiv::gfx::decode_qiv_boot_gpu_string(buf);
        }
        if (__system_property_get(boot_prop, buf) > 0 && buf[0] != '\0') {
            return qiv::gfx::decode_qiv_boot_gpu_string(buf);
        }
        return {};
    };
    const std::string gpu_vendor = read_gpu_prop("ro.vendor.qiv_gpu_vendor", "ro.boot.qiv_gpu_vendor");
    const std::string gpu_renderer = read_gpu_prop("ro.vendor.qiv_gpu_renderer", "ro.boot.qiv_gpu_renderer");
    if (const auto tier = qiv::gfx::lookup_adreno_tier_metadata(gpu_renderer); tier.has_value()) {
        pProperties->vendorID = tier->vulkan_vendor_id;
        pProperties->deviceID = tier->vulkan_device_id;
        pProperties->driverVersion = tier->vulkan_driver_version;
        std::memset(pProperties->deviceName, 0, sizeof(pProperties->deviceName));
        std::snprintf(pProperties->deviceName, VK_MAX_PHYSICAL_DEVICE_NAME_SIZE, "%s", tier->gl_renderer);
    } else {
        if (!gpu_renderer.empty()) {
            std::memset(pProperties->deviceName, 0, sizeof(pProperties->deviceName));
            std::snprintf(
                pProperties->deviceName, VK_MAX_PHYSICAL_DEVICE_NAME_SIZE, "%s", gpu_renderer.c_str());
        }
        if (!gpu_vendor.empty() || !gpu_renderer.empty()) {
            pProperties->vendorID =
                qiv::gfx::infer_vulkan_vendor_id(gpu_vendor, gpu_renderer, def_caps.vendor_id);
        }
    }

    bool any_uuid = false;
    for (uint8_t b : hc.pipeline_cache_uuid) {
        if (b != 0u) {
            any_uuid = true;
            break;
        }
    }
    if (any_uuid) {
        std::memcpy(pProperties->pipelineCacheUUID, hc.pipeline_cache_uuid, VK_UUID_SIZE);
    } else {
        std::memcpy(pProperties->pipelineCacheUUID, "QIVPLAYER_VK_13!", VK_UUID_SIZE);
    }

    auto& l = pProperties->limits;
    l.maxImageDimension1D = 4096u;
    l.maxImageDimension2D = std::max(4096u, hc.max_image_dimension_2d);
    l.maxImageDimension3D = std::max(256u, hc.max_image_dimension_3d);
    l.maxImageDimensionCube = std::max(4096u, hc.max_image_dimension_cube);
    l.maxImageArrayLayers = std::max(256u, hc.max_image_array_layers);
    l.maxTexelBufferElements = 65536u;
    l.maxUniformBufferRange = std::max(16384u, hc.max_uniform_buffer_range);
    l.maxStorageBufferRange = std::max(134217728u, hc.max_storage_buffer_range);
    l.maxPushConstantsSize = std::max(128u, hc.max_push_constants_size);
    l.maxMemoryAllocationCount = std::max(4096u, hc.max_memory_allocation_count);
    l.maxSamplerAllocationCount = std::max(4000u, hc.max_sampler_allocation_count);
    l.bufferImageGranularity = std::max<uint64_t>(1ULL, hc.buffer_image_granularity);
    l.sparseAddressSpaceSize = 0ULL;
    l.maxBoundDescriptorSets = std::max(4u, hc.max_bound_descriptor_sets);
    l.maxPerStageDescriptorSamplers = std::max(16u, hc.max_per_stage_descriptor_samplers);
    l.maxPerStageDescriptorUniformBuffers = std::max(12u, hc.max_per_stage_descriptor_uniform_buffers);
    l.maxPerStageDescriptorStorageBuffers = std::max(4u, hc.max_per_stage_descriptor_storage_buffers);
    l.maxPerStageDescriptorSampledImages = std::max(16u, hc.max_per_stage_descriptor_sampled_images);
    l.maxPerStageDescriptorStorageImages = std::max(4u, hc.max_per_stage_descriptor_storage_images);
    l.maxPerStageDescriptorInputAttachments = 4u;
    l.maxPerStageResources = 128u;
    l.maxDescriptorSetSamplers = l.maxPerStageDescriptorSamplers;
    l.maxDescriptorSetUniformBuffers = l.maxPerStageDescriptorUniformBuffers;
    l.maxDescriptorSetUniformBuffersDynamic = 8u;
    l.maxDescriptorSetStorageBuffers = l.maxPerStageDescriptorStorageBuffers;
    l.maxDescriptorSetStorageBuffersDynamic = 4u;
    l.maxDescriptorSetSampledImages = l.maxPerStageDescriptorSampledImages;
    l.maxDescriptorSetStorageImages = l.maxPerStageDescriptorStorageImages;
    l.maxDescriptorSetInputAttachments = 4u;
    l.maxVertexInputAttributes = std::max(16u, hc.max_vertex_input_attributes);
    l.maxVertexInputBindings = std::max(16u, hc.max_vertex_input_bindings);
    l.maxVertexInputAttributeOffset = std::max(2047u, hc.max_vertex_input_attribute_offset);
    l.maxVertexInputBindingStride = std::max(2048u, hc.max_vertex_input_binding_stride);
    l.maxVertexOutputComponents = std::max(64u, hc.max_vertex_output_components);
    l.maxFragmentInputComponents = std::max(64u, hc.max_fragment_input_components);
    l.maxFragmentOutputAttachments = std::max(4u, hc.max_fragment_output_attachments);
    l.maxFragmentCombinedOutputResources = 8u;
    l.maxComputeSharedMemorySize = std::max(16384u, hc.max_compute_shared_memory_size);
    l.maxComputeWorkGroupCount[0] = std::max(65535u, hc.max_compute_work_group_count[0]);
    l.maxComputeWorkGroupCount[1] = std::max(65535u, hc.max_compute_work_group_count[1]);
    l.maxComputeWorkGroupCount[2] = std::max(65535u, hc.max_compute_work_group_count[2]);
    l.maxComputeWorkGroupInvocations = std::max(128u, hc.max_compute_work_group_invocations);
    l.maxComputeWorkGroupSize[0] = std::max(128u, hc.max_compute_work_group_size[0]);
    l.maxComputeWorkGroupSize[1] = std::max(128u, hc.max_compute_work_group_size[1]);
    l.maxComputeWorkGroupSize[2] = std::max(64u, hc.max_compute_work_group_size[2]);
    l.subPixelPrecisionBits = 4u;
    l.subTexelPrecisionBits = 4u;
    l.mipmapPrecisionBits = 4u;
    l.maxDrawIndexedIndexValue =
        (hc.max_draw_indexed_index_value != 0u) ? hc.max_draw_indexed_index_value : ((1u << 24) - 1u);
    l.maxDrawIndirectCount =
        (hc.max_draw_indirect_count != 0u) ? hc.max_draw_indirect_count : 65535u;
    l.maxSamplerLodBias = std::max(2.0f, hc.max_sampler_lod_bias);
    l.maxSamplerAnisotropy = std::max(1.0f, hc.max_sampler_anisotropy);
    l.maxViewports = std::max(1u, hc.max_viewports);
    l.maxViewportDimensions[0] = l.maxImageDimension2D;
    l.maxViewportDimensions[1] = l.maxImageDimension2D;
    l.viewportBoundsRange[0] = -8192.0f;
    l.viewportBoundsRange[1] = 8191.0f;
    l.minMemoryMapAlignment = 64u;
    l.minTexelBufferOffsetAlignment = std::max<uint64_t>(16ULL, hc.min_texel_buffer_offset_alignment);
    l.minUniformBufferOffsetAlignment = std::max<uint64_t>(16ULL, hc.min_uniform_buffer_offset_alignment);
    l.minStorageBufferOffsetAlignment = std::max<uint64_t>(16ULL, hc.min_storage_buffer_offset_alignment);
    l.minTexelOffset = -8;
    l.maxTexelOffset = 7;
    l.minTexelGatherOffset = -8;
    l.maxTexelGatherOffset = 7;
    l.minInterpolationOffset = -0.5f;
    l.maxInterpolationOffset = 0.5f;
    l.maxFramebufferWidth = std::max(4096u, hc.max_framebuffer_width);
    l.maxFramebufferHeight = std::max(4096u, hc.max_framebuffer_height);
    l.maxFramebufferLayers = 256u;
    l.framebufferColorSampleCounts =
        (hc.supported_sample_counts_color != 0u) ? hc.supported_sample_counts_color
                                                 : (VK_SAMPLE_COUNT_1_BIT | VK_SAMPLE_COUNT_4_BIT);
    l.framebufferDepthSampleCounts =
        (hc.supported_sample_counts_depth != 0u) ? hc.supported_sample_counts_depth
                                                 : (VK_SAMPLE_COUNT_1_BIT | VK_SAMPLE_COUNT_4_BIT);
    l.framebufferStencilSampleCounts = l.framebufferDepthSampleCounts;
    l.framebufferNoAttachmentsSampleCounts = l.framebufferColorSampleCounts;
    l.maxColorAttachments = std::max(4u, hc.max_color_attachments);
    l.sampledImageColorSampleCounts = l.framebufferColorSampleCounts;
    l.sampledImageIntegerSampleCounts = VK_SAMPLE_COUNT_1_BIT;
    l.sampledImageDepthSampleCounts = l.framebufferDepthSampleCounts;
    l.sampledImageStencilSampleCounts = l.framebufferDepthSampleCounts;
    l.storageImageSampleCounts = VK_SAMPLE_COUNT_1_BIT;
    l.maxSampleMaskWords = 1u;
    l.timestampComputeAndGraphics = VK_TRUE;
    l.timestampPeriod = (hc.timestamp_period > 0.0f) ? hc.timestamp_period : 1.0f;
    l.maxClipDistances = 8u;
    l.maxCullDistances = 8u;
    l.maxCombinedClipAndCullDistances = 8u;
    l.discreteQueuePriorities = 2u;
    l.pointSizeRange[0] = 1.0f;
    l.pointSizeRange[1] = 64.0f;
    l.lineWidthRange[0] = 1.0f;
    l.lineWidthRange[1] = 1.0f;
    l.pointSizeGranularity = 1.0f;
    l.lineWidthGranularity = 1.0f;
    l.optimalBufferCopyOffsetAlignment = 1ULL;
    l.optimalBufferCopyRowPitchAlignment = 1ULL;
    l.nonCoherentAtomSize = std::max<uint64_t>(1ULL, hc.non_coherent_atom_size);
}

template <typename T>
void clear_chained_struct(T* s) noexcept {
    const VkStructureType saved_type = s->sType;
    void* saved_next = s->pNext;
    std::memset(s, 0, sizeof(*s));
    s->sType = saved_type;
    s->pNext = saved_next;
}

void fill_device_uuid(
    const uint8_t (&pipeline_cache_uuid)[VK_UUID_SIZE],
    uint32_t vendor_id,
    uint32_t device_id,
    uint8_t (&out_uuid)[VK_UUID_SIZE]) noexcept {
    std::memcpy(out_uuid, pipeline_cache_uuid, VK_UUID_SIZE);
    out_uuid[0] ^= static_cast<uint8_t>(vendor_id & 0xFFu);
    out_uuid[1] ^= static_cast<uint8_t>(device_id & 0xFFu);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkGetPhysicalDeviceProperties2(
    VkPhysicalDevice physicalDevice,
    VkPhysicalDeviceProperties2* pProperties) {
    if (pProperties == nullptr) {
        return;
    }
    qiv_vkGetPhysicalDeviceProperties(physicalDevice, &pProperties->properties);
    const auto& hc = caps_for_phys(physicalDevice);
    const uint32_t api_ver = pProperties->properties.apiVersion;
    const uint32_t vendor_id = pProperties->properties.vendorID;
    const uint32_t device_id = pProperties->properties.deviceID;
    const uint64_t max_mem_alloc =
        std::max<uint64_t>(hc.device_local_heap_bytes, 1ULL << 30);
    const uint32_t subgroup_sz = (hc.subgroup_size != 0u) ? hc.subgroup_size : 32u;

    for (auto* next = static_cast<VkBaseOutStructure*>(pProperties->pNext);
         next != nullptr;
         next = next->pNext) {
        switch (static_cast<uint32_t>(next->sType)) {
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES: {
                auto* dp = reinterpret_cast<VkPhysicalDeviceDriverProperties*>(next);
                clear_chained_struct(dp);
                fill_driver_properties(
                    vendor_id, api_ver, dp->driverID, dp->driverName, dp->driverInfo,
                    dp->conformanceVersion);
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES: {
                auto* idp = reinterpret_cast<VkPhysicalDeviceIDProperties*>(next);
                clear_chained_struct(idp);
                fill_device_uuid(
                    pProperties->properties.pipelineCacheUUID, vendor_id, device_id,
                    idp->deviceUUID);
                std::memcpy(idp->driverUUID, "QIVPLAYER-VK1300", VK_UUID_SIZE);
                idp->deviceNodeMask = 0u;
                idp->deviceLUIDValid = VK_FALSE;
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES: {
                auto* sp = reinterpret_cast<VkPhysicalDeviceSubgroupProperties*>(next);
                clear_chained_struct(sp);
                sp->subgroupSize = subgroup_sz;
                sp->supportedStages = VK_SHADER_STAGE_ALL_GRAPHICS | VK_SHADER_STAGE_COMPUTE_BIT;
                sp->supportedOperations = VK_SUBGROUP_FEATURE_BASIC_BIT;
                sp->quadOperationsInAllStages = VK_FALSE;
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_3_PROPERTIES: {
                auto* m3 = reinterpret_cast<VkPhysicalDeviceMaintenance3Properties*>(next);
                clear_chained_struct(m3);
                m3->maxPerSetDescriptors = 1024u;
                m3->maxMemoryAllocationSize = max_mem_alloc;
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_4_PROPERTIES: {
                auto* m4 = reinterpret_cast<VkPhysicalDeviceMaintenance4Properties*>(next);
                clear_chained_struct(m4);
                m4->maxBufferSize = max_mem_alloc;
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTIVIEW_PROPERTIES: {
                auto* mv = reinterpret_cast<VkPhysicalDeviceMultiviewProperties*>(next);
                clear_chained_struct(mv);
                mv->maxMultiviewViewCount = 6u;
                mv->maxMultiviewInstanceIndex = (1u << 27) - 1u;
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_PROPERTIES: {
                auto* tsp = reinterpret_cast<VkPhysicalDeviceTimelineSemaphoreProperties*>(next);
                clear_chained_struct(tsp);
                tsp->maxTimelineSemaphoreValueDifference = std::numeric_limits<uint64_t>::max();
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_STENCIL_RESOLVE_PROPERTIES: {
                auto* dsr = reinterpret_cast<VkPhysicalDeviceDepthStencilResolveProperties*>(next);
                clear_chained_struct(dsr);
                dsr->supportedDepthResolveModes = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT;
                dsr->supportedStencilResolveModes = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT;
                dsr->independentResolveNone = VK_FALSE;
                dsr->independentResolve = VK_FALSE;
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_INLINE_UNIFORM_BLOCK_PROPERTIES: {
                auto* iub = reinterpret_cast<VkPhysicalDeviceInlineUniformBlockProperties*>(next);
                clear_chained_struct(iub);
                iub->maxInlineUniformBlockSize =
                    std::max(256u, hc.max_inline_uniform_block_size);
                iub->maxPerStageDescriptorInlineUniformBlocks =
                    std::max(4u, hc.max_per_stage_descriptor_inline_uniform_blocks);
                iub->maxPerStageDescriptorUpdateAfterBindInlineUniformBlocks =
                    iub->maxPerStageDescriptorInlineUniformBlocks;
                iub->maxDescriptorSetInlineUniformBlocks =
                    std::max(4u, hc.max_descriptor_set_inline_uniform_blocks);
                iub->maxDescriptorSetUpdateAfterBindInlineUniformBlocks =
                    iub->maxDescriptorSetInlineUniformBlocks;
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_PROPERTIES: {
                auto* p11 = reinterpret_cast<VkPhysicalDeviceVulkan11Properties*>(next);
                clear_chained_struct(p11);
                fill_device_uuid(
                    pProperties->properties.pipelineCacheUUID, vendor_id, device_id,
                    p11->deviceUUID);
                std::memcpy(p11->driverUUID, "QIVPLAYER-VK1300", VK_UUID_SIZE);
                p11->deviceNodeMask = 0u;
                p11->deviceLUIDValid = VK_FALSE;
                p11->subgroupSize = subgroup_sz;
                p11->subgroupSupportedStages = VK_SHADER_STAGE_ALL_GRAPHICS | VK_SHADER_STAGE_COMPUTE_BIT;
                p11->subgroupSupportedOperations = VK_SUBGROUP_FEATURE_BASIC_BIT;
                p11->subgroupQuadOperationsInAllStages = VK_FALSE;
                p11->pointClippingBehavior = VK_POINT_CLIPPING_BEHAVIOR_ALL_CLIP_PLANES;
                p11->maxMultiviewViewCount = 6u;
                p11->maxMultiviewInstanceIndex = (1u << 27) - 1u;
                p11->protectedNoFault = VK_FALSE;
                p11->maxPerSetDescriptors = 1024u;
                p11->maxMemoryAllocationSize = max_mem_alloc;
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES: {
                auto* p12 = reinterpret_cast<VkPhysicalDeviceVulkan12Properties*>(next);
                clear_chained_struct(p12);
                fill_driver_properties(
                    vendor_id, api_ver, p12->driverID, p12->driverName, p12->driverInfo,
                    p12->conformanceVersion);
                p12->supportedDepthResolveModes = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT;
                p12->supportedStencilResolveModes = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT;
                p12->maxTimelineSemaphoreValueDifference = std::numeric_limits<uint64_t>::max();
                p12->framebufferIntegerColorSampleCounts = VK_SAMPLE_COUNT_1_BIT;
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES: {
                auto* p13 = reinterpret_cast<VkPhysicalDeviceVulkan13Properties*>(next);
                clear_chained_struct(p13);
                p13->minSubgroupSize = subgroup_sz;
                p13->maxSubgroupSize = subgroup_sz;
                p13->maxComputeWorkgroupSubgroups = 32u;
                p13->requiredSubgroupSizeStages = VK_SHADER_STAGE_COMPUTE_BIT;
                p13->maxInlineUniformBlockSize =
                    std::max(256u, hc.max_inline_uniform_block_size);
                p13->maxPerStageDescriptorInlineUniformBlocks =
                    std::max(4u, hc.max_per_stage_descriptor_inline_uniform_blocks);
                p13->maxPerStageDescriptorUpdateAfterBindInlineUniformBlocks =
                    p13->maxPerStageDescriptorInlineUniformBlocks;
                p13->maxDescriptorSetInlineUniformBlocks =
                    std::max(4u, hc.max_descriptor_set_inline_uniform_blocks);
                p13->maxDescriptorSetUpdateAfterBindInlineUniformBlocks =
                    p13->maxDescriptorSetInlineUniformBlocks;
                p13->maxInlineUniformTotalSize =
                    p13->maxInlineUniformBlockSize * p13->maxDescriptorSetInlineUniformBlocks;
                p13->storageTexelBufferOffsetAlignmentBytes =
                    pProperties->properties.limits.minTexelBufferOffsetAlignment;
                p13->uniformTexelBufferOffsetAlignmentBytes =
                    pProperties->properties.limits.minTexelBufferOffsetAlignment;
                p13->maxBufferSize = max_mem_alloc;
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENTATION_PROPERTIES_ANDROID: {
                auto* pp = reinterpret_cast<VkPhysicalDevicePresentationPropertiesANDROID*>(next);
                clear_chained_struct(pp);
                pp->sharedImage = VK_FALSE;
                break;
            }
            default:
                break;
        }
    }
}

VKAPI_ATTR void VKAPI_CALL qiv_vkGetPhysicalDeviceFeatures(
    VkPhysicalDevice physicalDevice,
    VkPhysicalDeviceFeatures* pFeatures) {
    if (pFeatures == nullptr) {
        return;
    }
    std::memset(pFeatures, 0, sizeof(*pFeatures));
    const auto& hc = caps_for_phys(physicalDevice);
    const uint64_t f = hc.feature_bits;
    auto bit = [f](uint64_t mask) noexcept -> VkBool32 {
        return ((f & mask) != 0ULL) ? VK_TRUE : VK_FALSE;
    };
    pFeatures->robustBufferAccess = bit(qiv::gfx::kVkFeatRobustBufferAccess);
    pFeatures->fullDrawIndexUint32 = bit(qiv::gfx::kVkFeatFullDrawIndexUint32);
    pFeatures->imageCubeArray = bit(qiv::gfx::kVkFeatImageCubeArray);
    pFeatures->independentBlend = bit(qiv::gfx::kVkFeatIndependentBlend);
    pFeatures->geometryShader = bit(qiv::gfx::kVkFeatGeometryShader);
    pFeatures->tessellationShader = bit(qiv::gfx::kVkFeatTessellationShader);
    pFeatures->sampleRateShading = bit(qiv::gfx::kVkFeatSampleRateShading);
    pFeatures->dualSrcBlend = bit(qiv::gfx::kVkFeatDualSrcBlend);
    pFeatures->logicOp = bit(qiv::gfx::kVkFeatLogicOp);
    pFeatures->multiDrawIndirect = bit(qiv::gfx::kVkFeatMultiDrawIndirect);
    pFeatures->drawIndirectFirstInstance = bit(qiv::gfx::kVkFeatDrawIndirectFirstInstance);
    pFeatures->depthClamp = bit(qiv::gfx::kVkFeatDepthClamp);
    pFeatures->depthBiasClamp = bit(qiv::gfx::kVkFeatDepthBiasClamp);
    pFeatures->fillModeNonSolid = bit(qiv::gfx::kVkFeatFillModeNonSolid);
    pFeatures->depthBounds = bit(qiv::gfx::kVkFeatDepthBounds);
    pFeatures->wideLines = bit(qiv::gfx::kVkFeatWideLines);
    pFeatures->largePoints = bit(qiv::gfx::kVkFeatLargePoints);
    pFeatures->alphaToOne = bit(qiv::gfx::kVkFeatAlphaToOne);
    pFeatures->multiViewport = bit(qiv::gfx::kVkFeatMultiViewport);
    pFeatures->samplerAnisotropy = bit(qiv::gfx::kVkFeatSamplerAnisotropy);
    pFeatures->textureCompressionETC2 =
        (((f & qiv::gfx::kVkFeatTextureCompressionETC2) != 0ULL) ||
         ((hc.ext_bits & (qiv::gfx::kVkExtNativeETC2 | qiv::gfx::kVkExtTranscodeETC2)) != 0ULL))
            ? VK_TRUE
            : VK_FALSE;
    pFeatures->textureCompressionASTC_LDR =
        (((f & qiv::gfx::kVkFeatTextureCompressionASTC_LDR) != 0ULL) ||
         ((hc.ext_bits & (qiv::gfx::kVkExtNativeASTC_LDR | qiv::gfx::kVkExtTranscodeASTC_LDR)) != 0ULL))
            ? VK_TRUE
            : VK_FALSE;
    pFeatures->textureCompressionBC = bit(qiv::gfx::kVkFeatTextureCompressionBC);
    pFeatures->occlusionQueryPrecise = bit(qiv::gfx::kVkFeatOcclusionQueryPrecise);
    pFeatures->pipelineStatisticsQuery = bit(qiv::gfx::kVkFeatPipelineStatisticsQuery);
    pFeatures->vertexPipelineStoresAndAtomics = bit(qiv::gfx::kVkFeatVertexPipelineStoresAndAtomics);
    pFeatures->fragmentStoresAndAtomics = bit(qiv::gfx::kVkFeatFragmentStoresAndAtomics);
    pFeatures->shaderTessellationAndGeometryPointSize =
        bit(qiv::gfx::kVkFeatShaderTessellationAndGeometryPointSize);
    pFeatures->shaderImageGatherExtended = bit(qiv::gfx::kVkFeatShaderImageGatherExtended);
    pFeatures->shaderStorageImageExtendedFormats =
        bit(qiv::gfx::kVkFeatShaderStorageImageExtendedFormats);
    pFeatures->shaderStorageImageMultisample = bit(qiv::gfx::kVkFeatShaderStorageImageMultisample);
    pFeatures->shaderStorageImageReadWithoutFormat =
        bit(qiv::gfx::kVkFeatShaderStorageImageReadWithoutFormat);
    pFeatures->shaderStorageImageWriteWithoutFormat =
        bit(qiv::gfx::kVkFeatShaderStorageImageWriteWithoutFormat);
    pFeatures->shaderUniformBufferArrayDynamicIndexing =
        bit(qiv::gfx::kVkFeatShaderUniformBufferArrayDynamicIndexing);
    pFeatures->shaderSampledImageArrayDynamicIndexing =
        bit(qiv::gfx::kVkFeatShaderSampledImageArrayDynamicIndexing);
    pFeatures->shaderStorageBufferArrayDynamicIndexing =
        bit(qiv::gfx::kVkFeatShaderStorageBufferArrayDynamicIndexing);
    pFeatures->shaderStorageImageArrayDynamicIndexing =
        bit(qiv::gfx::kVkFeatShaderStorageImageArrayDynamicIndexing);
    pFeatures->shaderClipDistance = bit(qiv::gfx::kVkFeatShaderClipDistance);
    pFeatures->shaderCullDistance = bit(qiv::gfx::kVkFeatShaderCullDistance);
    pFeatures->shaderFloat64 = bit(qiv::gfx::kVkFeatShaderFloat64);
    pFeatures->shaderInt64 = bit(qiv::gfx::kVkFeatShaderInt64);
    pFeatures->shaderInt16 = bit(qiv::gfx::kVkFeatShaderInt16);
    pFeatures->inheritedQueries = bit(qiv::gfx::kVkFeatInheritedQueries);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkGetPhysicalDeviceFeatures2(
    VkPhysicalDevice physicalDevice,
    VkPhysicalDeviceFeatures2* pFeatures) {
    if (pFeatures == nullptr) {
        return;
    }
    qiv_vkGetPhysicalDeviceFeatures(physicalDevice, &pFeatures->features);
    const auto& hc = caps_for_phys(physicalDevice);
    auto b11 = [&](uint64_t m) noexcept -> VkBool32 {
        return ((hc.vk11_feature_bits & m) != 0ULL) ? VK_TRUE : VK_FALSE;
    };
    auto b12 = [&](uint64_t m) noexcept -> VkBool32 {
        return ((hc.vk12_feature_bits & m) != 0ULL) ? VK_TRUE : VK_FALSE;
    };
    auto b13 = [&](uint64_t m) noexcept -> VkBool32 {
        return ((hc.vk13_feature_bits & m) != 0ULL) ? VK_TRUE : VK_FALSE;
    };
    auto bext = [&](uint64_t m) noexcept -> VkBool32 {
        return ((hc.ext_bits & m) != 0ULL) ? VK_TRUE : VK_FALSE;
    };

    for (auto* next = static_cast<VkBaseOutStructure*>(pFeatures->pNext);
         next != nullptr;
         next = next->pNext) {
        switch (static_cast<uint32_t>(next->sType)) {
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES: {
                auto* f = reinterpret_cast<VkPhysicalDeviceVulkan11Features*>(next);
                clear_chained_struct(f);
                f->storageBuffer16BitAccess = b11(qiv::gfx::kVk11FeatStorageBuffer16BitAccess);
                f->uniformAndStorageBuffer16BitAccess =
                    b11(qiv::gfx::kVk11FeatUniformAndStorageBuffer16);
                f->storagePushConstant16 = b11(qiv::gfx::kVk11FeatStoragePushConstant16);
                f->storageInputOutput16 = b11(qiv::gfx::kVk11FeatStorageInputOutput16);
                f->multiview = b11(qiv::gfx::kVk11FeatMultiview);
                f->multiviewGeometryShader = VK_FALSE;
                f->multiviewTessellationShader = VK_FALSE;
                f->variablePointersStorageBuffer = VK_FALSE;
                f->variablePointers = VK_FALSE;
                f->protectedMemory = VK_FALSE;
                f->samplerYcbcrConversion = VK_FALSE;
                f->shaderDrawParameters = b11(qiv::gfx::kVk11FeatShaderDrawParameters);
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES: {
                auto* f = reinterpret_cast<VkPhysicalDeviceVulkan12Features*>(next);
                clear_chained_struct(f);
                f->samplerMirrorClampToEdge = b12(qiv::gfx::kVk12FeatSamplerMirrorClampToEdge);
                f->drawIndirectCount = b12(qiv::gfx::kVk12FeatDrawIndirectCount);
                f->storageBuffer8BitAccess = b12(qiv::gfx::kVk12FeatStorageBuffer8BitAccess);
                f->uniformAndStorageBuffer8BitAccess =
                    b12(qiv::gfx::kVk12FeatUniformAndStorageBuffer8Bit);
                f->storagePushConstant8 = b12(qiv::gfx::kVk12FeatStoragePushConstant8);
                f->shaderFloat16 = b12(qiv::gfx::kVk12FeatShaderFloat16);
                f->shaderInt8 = b12(qiv::gfx::kVk12FeatShaderInt8);
                f->descriptorIndexing = b12(qiv::gfx::kVk12FeatDescriptorIndexing);
                f->runtimeDescriptorArray = b12(qiv::gfx::kVk12FeatRuntimeDescriptorArray);
                f->samplerFilterMinmax = b12(qiv::gfx::kVk12FeatSamplerFilterMinmax);
                f->scalarBlockLayout = b12(qiv::gfx::kVk12FeatScalarBlockLayout);
                f->imagelessFramebuffer = b12(qiv::gfx::kVk12FeatImagelessFramebuffer);
                f->uniformBufferStandardLayout = b12(qiv::gfx::kVk12FeatUniformBufferStandardLayout);
                f->shaderSubgroupExtendedTypes = b12(qiv::gfx::kVk12FeatShaderSubgroupExtendedTypes);
                f->separateDepthStencilLayouts = b12(qiv::gfx::kVk12FeatSeparateDepthStencilLayouts);
                f->hostQueryReset = b12(qiv::gfx::kVk12FeatHostQueryReset);
                f->timelineSemaphore = b12(qiv::gfx::kVk12FeatTimelineSemaphore);
                f->vulkanMemoryModel = b12(qiv::gfx::kVk12FeatVulkanMemoryModel);
                f->vulkanMemoryModelDeviceScope = b12(qiv::gfx::kVk12FeatVulkanMemoryModelDeviceScope);
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES: {
                auto* f = reinterpret_cast<VkPhysicalDeviceVulkan13Features*>(next);
                clear_chained_struct(f);
                f->robustImageAccess = b13(qiv::gfx::kVk13FeatRobustImageAccess);
                f->inlineUniformBlock = b13(qiv::gfx::kVk13FeatInlineUniformBlock);
                f->descriptorBindingInlineUniformBlockUpdateAfterBind =
                    b13(qiv::gfx::kVk13FeatDescriptorBindingInlineUnifBlock);
                f->pipelineCreationCacheControl = b13(qiv::gfx::kVk13FeatPipelineCreationCacheControl);
                f->privateData = VK_TRUE;
                f->shaderDemoteToHelperInvocation =
                    b13(qiv::gfx::kVk13FeatShaderDemoteToHelperInvocation);
                f->shaderTerminateInvocation = b13(qiv::gfx::kVk13FeatShaderTerminateInvocation);
                f->subgroupSizeControl = b13(qiv::gfx::kVk13FeatSubgroupSizeControl);
                f->computeFullSubgroups = b13(qiv::gfx::kVk13FeatComputeFullSubgroups);
                f->synchronization2 = b13(qiv::gfx::kVk13FeatSynchronization2);
                f->textureCompressionASTC_HDR = b13(qiv::gfx::kVk13FeatTextureCompressionASTC_HDR);
                f->shaderZeroInitializeWorkgroupMemory =
                    b13(qiv::gfx::kVk13FeatShaderZeroInitializeWorkgroupMem);
                f->dynamicRendering = b13(qiv::gfx::kVk13FeatDynamicRendering);
                f->shaderIntegerDotProduct = b13(qiv::gfx::kVk13FeatShaderIntegerDotProduct);
                f->maintenance4 = b13(qiv::gfx::kVk13FeatMaintenance4);
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES: {
                auto* f = reinterpret_cast<VkPhysicalDeviceTimelineSemaphoreFeatures*>(next);
                clear_chained_struct(f);
                f->timelineSemaphore = b12(qiv::gfx::kVk12FeatTimelineSemaphore);
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES: {
                auto* f = reinterpret_cast<VkPhysicalDeviceSynchronization2Features*>(next);
                clear_chained_struct(f);
                f->synchronization2 = b13(qiv::gfx::kVk13FeatSynchronization2);
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES: {
                auto* f = reinterpret_cast<VkPhysicalDeviceDynamicRenderingFeatures*>(next);
                clear_chained_struct(f);
                f->dynamicRendering = b13(qiv::gfx::kVk13FeatDynamicRendering);
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGELESS_FRAMEBUFFER_FEATURES: {
                auto* f = reinterpret_cast<VkPhysicalDeviceImagelessFramebufferFeatures*>(next);
                clear_chained_struct(f);
                f->imagelessFramebuffer = b12(qiv::gfx::kVk12FeatImagelessFramebuffer);
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_QUERY_RESET_FEATURES: {
                auto* f = reinterpret_cast<VkPhysicalDeviceHostQueryResetFeatures*>(next);
                clear_chained_struct(f);
                f->hostQueryReset = b12(qiv::gfx::kVk12FeatHostQueryReset);
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SEPARATE_DEPTH_STENCIL_LAYOUTS_FEATURES: {
                auto* f = reinterpret_cast<VkPhysicalDeviceSeparateDepthStencilLayoutsFeatures*>(next);
                clear_chained_struct(f);
                f->separateDepthStencilLayouts = b12(qiv::gfx::kVk12FeatSeparateDepthStencilLayouts);
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_16BIT_STORAGE_FEATURES: {
                auto* f = reinterpret_cast<VkPhysicalDevice16BitStorageFeatures*>(next);
                clear_chained_struct(f);
                f->storageBuffer16BitAccess = b11(qiv::gfx::kVk11FeatStorageBuffer16BitAccess);
                f->uniformAndStorageBuffer16BitAccess =
                    b11(qiv::gfx::kVk11FeatUniformAndStorageBuffer16);
                f->storagePushConstant16 = b11(qiv::gfx::kVk11FeatStoragePushConstant16);
                f->storageInputOutput16 = b11(qiv::gfx::kVk11FeatStorageInputOutput16);
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_8BIT_STORAGE_FEATURES: {
                auto* f = reinterpret_cast<VkPhysicalDevice8BitStorageFeatures*>(next);
                clear_chained_struct(f);
                f->storageBuffer8BitAccess = b12(qiv::gfx::kVk12FeatStorageBuffer8BitAccess);
                f->uniformAndStorageBuffer8BitAccess =
                    b12(qiv::gfx::kVk12FeatUniformAndStorageBuffer8Bit);
                f->storagePushConstant8 = b12(qiv::gfx::kVk12FeatStoragePushConstant8);
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES: {
                auto* f = reinterpret_cast<VkPhysicalDeviceShaderFloat16Int8Features*>(next);
                clear_chained_struct(f);
                f->shaderFloat16 = b12(qiv::gfx::kVk12FeatShaderFloat16);
                f->shaderInt8 = b12(qiv::gfx::kVk12FeatShaderInt8);
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SCALAR_BLOCK_LAYOUT_FEATURES: {
                auto* f = reinterpret_cast<VkPhysicalDeviceScalarBlockLayoutFeatures*>(next);
                clear_chained_struct(f);
                f->scalarBlockLayout = b12(qiv::gfx::kVk12FeatScalarBlockLayout);
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_UNIFORM_BUFFER_STANDARD_LAYOUT_FEATURES: {
                auto* f =
                    reinterpret_cast<VkPhysicalDeviceUniformBufferStandardLayoutFeatures*>(next);
                clear_chained_struct(f);
                f->uniformBufferStandardLayout = b12(qiv::gfx::kVk12FeatUniformBufferStandardLayout);
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTIVIEW_FEATURES: {
                auto* f = reinterpret_cast<VkPhysicalDeviceMultiviewFeatures*>(next);
                clear_chained_struct(f);
                f->multiview = b11(qiv::gfx::kVk11FeatMultiview);
                f->multiviewGeometryShader = VK_FALSE;
                f->multiviewTessellationShader = VK_FALSE;
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DRAW_PARAMETERS_FEATURES: {
                auto* f = reinterpret_cast<VkPhysicalDeviceShaderDrawParametersFeatures*>(next);
                clear_chained_struct(f);
                f->shaderDrawParameters = b11(qiv::gfx::kVk11FeatShaderDrawParameters);
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_INLINE_UNIFORM_BLOCK_FEATURES: {
                auto* f = reinterpret_cast<VkPhysicalDeviceInlineUniformBlockFeatures*>(next);
                clear_chained_struct(f);
                f->inlineUniformBlock = b13(qiv::gfx::kVk13FeatInlineUniformBlock);
                f->descriptorBindingInlineUniformBlockUpdateAfterBind =
                    b13(qiv::gfx::kVk13FeatDescriptorBindingInlineUnifBlock);
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRIVATE_DATA_FEATURES: {
                auto* f = reinterpret_cast<VkPhysicalDevicePrivateDataFeatures*>(next);
                clear_chained_struct(f);
                f->privateData = VK_TRUE;
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT: {
                auto* f = reinterpret_cast<VkPhysicalDeviceExtendedDynamicStateFeaturesEXT*>(next);
                clear_chained_struct(f);
                f->extendedDynamicState = bext(qiv::gfx::kVkExtExtendedDynamicState);
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_2_FEATURES_EXT: {
                auto* f = reinterpret_cast<VkPhysicalDeviceExtendedDynamicState2FeaturesEXT*>(next);
                clear_chained_struct(f);
                f->extendedDynamicState2 = bext(qiv::gfx::kVkExtExtendedDynamicState2);
                f->extendedDynamicState2LogicOp = VK_FALSE;
                f->extendedDynamicState2PatchControlPoints = VK_FALSE;
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_4_FEATURES: {
                auto* f = reinterpret_cast<VkPhysicalDeviceMaintenance4Features*>(next);
                clear_chained_struct(f);
                f->maintenance4 = b13(qiv::gfx::kVk13FeatMaintenance4);
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLER_YCBCR_CONVERSION_FEATURES: {
                auto* f = reinterpret_cast<VkPhysicalDeviceSamplerYcbcrConversionFeatures*>(next);
                clear_chained_struct(f);
                f->samplerYcbcrConversion = VK_FALSE;
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES: {
                auto* f = reinterpret_cast<VkPhysicalDeviceDescriptorIndexingFeatures*>(next);
                clear_chained_struct(f);
                f->runtimeDescriptorArray = b12(qiv::gfx::kVk12FeatRuntimeDescriptorArray);
                break;
            }
            default:
                break;
        }
    }
}

VKAPI_ATTR void VKAPI_CALL qiv_vkGetPhysicalDeviceQueueFamilyProperties(
    VkPhysicalDevice /*physicalDevice*/,
    uint32_t* pQueueFamilyPropertyCount,
    VkQueueFamilyProperties* pQueueFamilyProperties) {
    if (pQueueFamilyPropertyCount == nullptr) {
        return;
    }
    if (pQueueFamilyProperties == nullptr) {
        *pQueueFamilyPropertyCount = 1u;
        return;
    }
    if (*pQueueFamilyPropertyCount >= 1u) {
        pQueueFamilyProperties[0].queueFlags =
            VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT;
        pQueueFamilyProperties[0].queueCount = 1u;
        pQueueFamilyProperties[0].timestampValidBits = 64u;
        pQueueFamilyProperties[0].minImageTransferGranularity = {1u, 1u, 1u};
        *pQueueFamilyPropertyCount = 1u;
    }
}

VKAPI_ATTR void VKAPI_CALL qiv_vkGetPhysicalDeviceQueueFamilyProperties2(
    VkPhysicalDevice physicalDevice,
    uint32_t* pQueueFamilyPropertyCount,
    VkQueueFamilyProperties2* pQueueFamilyProperties) {
    if (pQueueFamilyPropertyCount == nullptr) {
        return;
    }
    if (pQueueFamilyProperties == nullptr) {
        *pQueueFamilyPropertyCount = 1u;
        return;
    }
    if (*pQueueFamilyPropertyCount >= 1u) {
        uint32_t one = 1u;
        qiv_vkGetPhysicalDeviceQueueFamilyProperties(
            physicalDevice, &one, &pQueueFamilyProperties[0].queueFamilyProperties);
        *pQueueFamilyPropertyCount = 1u;
    }
}

VKAPI_ATTR void VKAPI_CALL qiv_vkGetPhysicalDeviceMemoryProperties(
    VkPhysicalDevice physicalDevice,
    VkPhysicalDeviceMemoryProperties* pMemoryProperties) {
    if (pMemoryProperties == nullptr) {
        return;
    }
    std::memset(pMemoryProperties, 0, sizeof(*pMemoryProperties));
    const auto& hc = caps_for_phys(physicalDevice);
    const uint64_t dev_heap =
        (hc.device_local_heap_bytes != 0ULL) ? hc.device_local_heap_bytes : (2ULL << 30);
    const uint64_t host_heap =
        (hc.host_visible_heap_bytes != 0ULL) ? hc.host_visible_heap_bytes : (512ULL << 20);

    pMemoryProperties->memoryHeapCount = 2u;
    pMemoryProperties->memoryHeaps[0].size = dev_heap;
    pMemoryProperties->memoryHeaps[0].flags = VK_MEMORY_HEAP_DEVICE_LOCAL_BIT;
    pMemoryProperties->memoryHeaps[1].size = host_heap;
    pMemoryProperties->memoryHeaps[1].flags = 0u;

    pMemoryProperties->memoryTypeCount = 2u;
    pMemoryProperties->memoryTypes[0].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    pMemoryProperties->memoryTypes[0].heapIndex = 0u;
    pMemoryProperties->memoryTypes[1].propertyFlags =
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    pMemoryProperties->memoryTypes[1].heapIndex = 1u;
}

VKAPI_ATTR void VKAPI_CALL qiv_vkGetPhysicalDeviceMemoryProperties2(
    VkPhysicalDevice physicalDevice,
    VkPhysicalDeviceMemoryProperties2* pMemoryProperties) {
    if (pMemoryProperties != nullptr) {
        qiv_vkGetPhysicalDeviceMemoryProperties(physicalDevice, &pMemoryProperties->memoryProperties);
    }
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkEnumerateDeviceExtensionProperties(
    VkPhysicalDevice physicalDevice,
    const char* pLayerName,
    uint32_t* pPropertyCount,
    VkExtensionProperties* pProperties) {
    if (pPropertyCount == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (pLayerName != nullptr) {
        *pPropertyCount = 0u;
        return VK_SUCCESS;
    }
    const auto& hc = caps_for_phys(physicalDevice);
    const auto exts = qiv::vk::build_honest_device_extensions(hc);
    const uint32_t total = static_cast<uint32_t>(exts.size());
    if (pProperties == nullptr) {
        *pPropertyCount = total;
        return VK_SUCCESS;
    }
    const uint32_t copy_n = std::min<uint32_t>(*pPropertyCount, total);
    for (uint32_t i = 0u; i < copy_n; ++i) {
        std::memset(&pProperties[i], 0, sizeof(VkExtensionProperties));
        std::snprintf(
            pProperties[i].extensionName, VK_MAX_EXTENSION_NAME_SIZE, "%s", exts[i].name);
        pProperties[i].specVersion = exts[i].spec_version;
    }
    *pPropertyCount = copy_n;
    return (copy_n < total) ? VK_INCOMPLETE : VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkEnumerateDeviceLayerProperties(
    VkPhysicalDevice /*physicalDevice*/,
    uint32_t* pPropertyCount,
    VkLayerProperties* /*pProperties*/) {
    if (pPropertyCount == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    *pPropertyCount = 0u;
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL qiv_vkGetPhysicalDeviceFormatProperties(
    VkPhysicalDevice physicalDevice,
    VkFormat format,
    VkFormatProperties* pFormatProperties) {
    if (pFormatProperties == nullptr) {
        return;
    }
    const auto& hc = caps_for_phys(physicalDevice);
    VkFormatFeatureFlags2 lin2 = 0ULL;
    VkFormatFeatureFlags2 opt2 = 0ULL;
    VkFormatFeatureFlags2 buf2 = 0ULL;
    compute_format_properties(hc, format, lin2, opt2, buf2);
    pFormatProperties->linearTilingFeatures = static_cast<VkFormatFeatureFlags>(lin2);
    pFormatProperties->optimalTilingFeatures = static_cast<VkFormatFeatureFlags>(opt2);
    pFormatProperties->bufferFeatures = static_cast<VkFormatFeatureFlags>(buf2);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkGetPhysicalDeviceFormatProperties2(
    VkPhysicalDevice physicalDevice,
    VkFormat format,
    VkFormatProperties2* pFormatProperties) {
    if (pFormatProperties == nullptr) {
        return;
    }
    const auto& hc = caps_for_phys(physicalDevice);
    VkFormatFeatureFlags2 lin2 = 0ULL;
    VkFormatFeatureFlags2 opt2 = 0ULL;
    VkFormatFeatureFlags2 buf2 = 0ULL;
    compute_format_properties(hc, format, lin2, opt2, buf2);
    pFormatProperties->formatProperties.linearTilingFeatures = static_cast<VkFormatFeatureFlags>(lin2);
    pFormatProperties->formatProperties.optimalTilingFeatures = static_cast<VkFormatFeatureFlags>(opt2);
    pFormatProperties->formatProperties.bufferFeatures = static_cast<VkFormatFeatureFlags>(buf2);
    for (auto* next = static_cast<VkBaseOutStructure*>(pFormatProperties->pNext);
         next != nullptr;
         next = next->pNext) {
        if (next->sType == VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3) {
            auto* fp3 = reinterpret_cast<VkFormatProperties3*>(next);
            fp3->linearTilingFeatures = lin2;
            fp3->optimalTilingFeatures = opt2;
            fp3->bufferFeatures = buf2;
        }
    }
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkGetPhysicalDeviceImageFormatProperties(
    VkPhysicalDevice physicalDevice,
    VkFormat format,
    VkImageType type,
    VkImageTiling tiling,
    VkImageUsageFlags usage,
    VkImageCreateFlags /*flags*/,
    VkImageFormatProperties* pImageFormatProperties) {
    if (pImageFormatProperties == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    std::memset(pImageFormatProperties, 0, sizeof(*pImageFormatProperties));
    const auto& hc = caps_for_phys(physicalDevice);
    VkFormatFeatureFlags2 lin2 = 0ULL;
    VkFormatFeatureFlags2 opt2 = 0ULL;
    VkFormatFeatureFlags2 buf2 = 0ULL;
    compute_format_properties(hc, format, lin2, opt2, buf2);
    (void)buf2;

    const VkFormatFeatureFlags2 tiling_feats =
        (tiling == VK_IMAGE_TILING_LINEAR) ? lin2 : opt2;
    if (tiling_feats == 0ULL) {
        return VK_ERROR_FORMAT_NOT_SUPPORTED;
    }

    const bool is_transcoded_only =
        (is_etc2_eac_format(format) && (hc.ext_bits & qiv::gfx::kVkExtNativeETC2) == 0ULL) ||
        (is_astc_ldr_format(format) && (hc.ext_bits & qiv::gfx::kVkExtNativeASTC_LDR) == 0ULL);
    if (is_transcoded_only && (type != VK_IMAGE_TYPE_2D || tiling != VK_IMAGE_TILING_OPTIMAL)) {
        return VK_ERROR_FORMAT_NOT_SUPPORTED;
    }
    if ((usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) != 0u &&
        (tiling_feats & VK_FORMAT_FEATURE_2_COLOR_ATTACHMENT_BIT) == 0ULL) {
        return VK_ERROR_FORMAT_NOT_SUPPORTED;
    }
    if ((usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT) != 0u &&
        (tiling_feats & VK_FORMAT_FEATURE_2_DEPTH_STENCIL_ATTACHMENT_BIT) == 0ULL) {
        return VK_ERROR_FORMAT_NOT_SUPPORTED;
    }
    if ((usage & VK_IMAGE_USAGE_STORAGE_BIT) != 0u &&
        (tiling_feats & VK_FORMAT_FEATURE_2_STORAGE_IMAGE_BIT) == 0ULL) {
        return VK_ERROR_FORMAT_NOT_SUPPORTED;
    }

    const uint32_t dim2d = std::max(4096u, hc.max_image_dimension_2d);
    const uint32_t dim3d = std::max(256u, hc.max_image_dimension_3d);
    const uint32_t layers = std::max(256u, hc.max_image_array_layers);

    switch (type) {
        case VK_IMAGE_TYPE_1D:
            pImageFormatProperties->maxExtent = {dim2d, 1u, 1u};
            pImageFormatProperties->maxMipLevels = 13u;
            pImageFormatProperties->maxArrayLayers = layers;
            pImageFormatProperties->sampleCounts = VK_SAMPLE_COUNT_1_BIT;
            break;
        case VK_IMAGE_TYPE_2D:
            pImageFormatProperties->maxExtent = {dim2d, dim2d, 1u};
            pImageFormatProperties->maxMipLevels = 14u;
            pImageFormatProperties->maxArrayLayers = layers;
            pImageFormatProperties->sampleCounts =
                (tiling == VK_IMAGE_TILING_OPTIMAL &&
                 (usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                           VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)) != 0u)
                    ? (VK_SAMPLE_COUNT_1_BIT | VK_SAMPLE_COUNT_4_BIT)
                    : VK_SAMPLE_COUNT_1_BIT;
            break;
        case VK_IMAGE_TYPE_3D:
            pImageFormatProperties->maxExtent = {dim3d, dim3d, dim3d};
            pImageFormatProperties->maxMipLevels = 12u;
            pImageFormatProperties->maxArrayLayers = 1u;
            pImageFormatProperties->sampleCounts = VK_SAMPLE_COUNT_1_BIT;
            break;
        default:
            return VK_ERROR_FORMAT_NOT_SUPPORTED;
    }
    pImageFormatProperties->maxResourceSize = 1ULL << 30;
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkGetPhysicalDeviceImageFormatProperties2(
    VkPhysicalDevice physicalDevice,
    const VkPhysicalDeviceImageFormatInfo2* pImageFormatInfo,
    VkImageFormatProperties2* pImageFormatProperties) {
    if (pImageFormatInfo == nullptr || pImageFormatProperties == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (const auto* ext_info = find_pnext<VkPhysicalDeviceExternalImageFormatInfo>(
            pImageFormatInfo->pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO);
        ext_info != nullptr && ext_info->handleType != 0u) {
        return VK_ERROR_FORMAT_NOT_SUPPORTED;
    }
    const VkResult res = qiv_vkGetPhysicalDeviceImageFormatProperties(
        physicalDevice,
        pImageFormatInfo->format,
        pImageFormatInfo->type,
        pImageFormatInfo->tiling,
        pImageFormatInfo->usage,
        pImageFormatInfo->flags,
        &pImageFormatProperties->imageFormatProperties);
    for (auto* next = static_cast<VkBaseOutStructure*>(pImageFormatProperties->pNext);
         next != nullptr;
         next = next->pNext) {
        if (next->sType == VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES) {
            auto* ep = reinterpret_cast<VkExternalImageFormatProperties*>(next);
            ep->externalMemoryProperties = {};
        }
    }
    return res;
}

VKAPI_ATTR void VKAPI_CALL qiv_vkGetPhysicalDeviceSparseImageFormatProperties(
    VkPhysicalDevice /*physicalDevice*/,
    VkFormat /*format*/,
    VkImageType /*type*/,
    VkSampleCountFlagBits /*samples*/,
    VkImageUsageFlags /*usage*/,
    VkImageTiling /*tiling*/,
    uint32_t* pPropertyCount,
    VkSparseImageFormatProperties* /*pProperties*/) {
    if (pPropertyCount != nullptr) {
        *pPropertyCount = 0u;
    }
}

VKAPI_ATTR void VKAPI_CALL qiv_vkGetPhysicalDeviceSparseImageFormatProperties2(
    VkPhysicalDevice /*physicalDevice*/,
    const VkPhysicalDeviceSparseImageFormatInfo2* /*pFormatInfo*/,
    uint32_t* pPropertyCount,
    VkSparseImageFormatProperties2* /*pProperties*/) {
    if (pPropertyCount != nullptr) {
        *pPropertyCount = 0u;
    }
}

VKAPI_ATTR void VKAPI_CALL qiv_vkGetPhysicalDeviceExternalBufferProperties(
    VkPhysicalDevice /*physicalDevice*/,
    const VkPhysicalDeviceExternalBufferInfo* /*pExternalBufferInfo*/,
    VkExternalBufferProperties* pExternalBufferProperties) {
    if (pExternalBufferProperties != nullptr) {
        pExternalBufferProperties->externalMemoryProperties = {};
    }
}

VKAPI_ATTR void VKAPI_CALL qiv_vkGetPhysicalDeviceExternalSemaphoreProperties(
    VkPhysicalDevice /*physicalDevice*/,
    const VkPhysicalDeviceExternalSemaphoreInfo* /*pExternalSemaphoreInfo*/,
    VkExternalSemaphoreProperties* pExternalSemaphoreProperties) {
    if (pExternalSemaphoreProperties != nullptr) {
        pExternalSemaphoreProperties->exportFromImportedHandleTypes = 0u;
        pExternalSemaphoreProperties->compatibleHandleTypes = 0u;
        pExternalSemaphoreProperties->externalSemaphoreFeatures = 0u;
    }
}

VKAPI_ATTR void VKAPI_CALL qiv_vkGetPhysicalDeviceExternalFenceProperties(
    VkPhysicalDevice /*physicalDevice*/,
    const VkPhysicalDeviceExternalFenceInfo* /*pExternalFenceInfo*/,
    VkExternalFenceProperties* pExternalFenceProperties) {
    if (pExternalFenceProperties != nullptr) {
        pExternalFenceProperties->exportFromImportedHandleTypes = 0u;
        pExternalFenceProperties->compatibleHandleTypes = 0u;
        pExternalFenceProperties->externalFenceFeatures = 0u;
    }
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkGetPhysicalDeviceToolProperties(
    VkPhysicalDevice /*physicalDevice*/,
    uint32_t* pToolCount,
    VkPhysicalDeviceToolProperties* /*pToolProperties*/) {
    if (pToolCount == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    *pToolCount = 0u;
    return VK_SUCCESS;
}

// =========================================================================
// Device, Queue & Synchronization Entrypoints
// =========================================================================

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkCreateDevice(
    VkPhysicalDevice physicalDevice,
    const VkDeviceCreateInfo* pCreateInfo,
    const VkAllocationCallbacks* /*pAllocator*/,
    VkDevice* pDevice) {
    auto* phys = reinterpret_cast<QivVkPhysicalDeviceObj*>(physicalDevice);
    if (phys == nullptr || phys->instance == nullptr || pDevice == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (!phys->instance->host_vk_available) {
        return VK_ERROR_INCOMPATIBLE_DRIVER;
    }
    if (pCreateInfo != nullptr && pCreateInfo->enabledExtensionCount > 0u) {
        if (pCreateInfo->ppEnabledExtensionNames == nullptr) {
            return VK_ERROR_EXTENSION_NOT_PRESENT;
        }
        const auto supported = qiv::vk::build_honest_device_extensions(phys->instance->host_caps);
        for (uint32_t i = 0u; i < pCreateInfo->enabledExtensionCount; ++i) {
            const char* req = pCreateInfo->ppEnabledExtensionNames[i];
            if (req == nullptr) {
                return VK_ERROR_EXTENSION_NOT_PRESENT;
            }
            bool found = false;
            for (const auto& s : supported) {
                if (std::strcmp(req, s.name) == 0) {
                    found = true;
                    break;
                }
            }
            if (!found) {
                return VK_ERROR_EXTENSION_NOT_PRESENT;
            }
        }
    }

    auto* dev = new (std::nothrow) QivVkDeviceObj{};
    if (dev == nullptr) {
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    dev->dispatch.magic = HWVULKAN_DISPATCH_MAGIC;
    dev->phys = phys;
    dev->queue.dispatch.magic = HWVULKAN_DISPATCH_MAGIC;
    dev->queue.device = dev;
    dev->queue.family_index = 0u;
    dev->queue.queue_index = 0u;

    if (!dev->conn.open_and_connect(qiv::vk::QivVkConnection::kAsgFlagVulkanStream)) {
        delete dev;
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    const VkResult fence_res = wire_create_handle(
        dev,
        QIV_VK_OP_vkCreateFence,
        [](qiv::gfx::VkWireWriter& w) { return w.write_pod<uint32_t>(0u); },
        [dev](uint64_t id) { dev->wait_idle_fence_id = id; });
    if (fence_res != VK_SUCCESS) {
        dev->conn.close();
        delete dev;
        return fence_res;
    }

    *pDevice = reinterpret_cast<VkDevice>(dev);
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkDeviceWaitIdle(VkDevice device) {
    auto* dev = reinterpret_cast<QivVkDeviceObj*>(device);
    if (dev == nullptr) {
        return VK_ERROR_DEVICE_LOST;
    }
    if (!dev->conn.is_connected()) {
        return VK_ERROR_DEVICE_LOST;
    }
    std::lock_guard idle_lock(dev->wait_idle_mutex);
    if (dev->wait_idle_fence_id == 0ULL) {
        return VK_ERROR_DEVICE_LOST;
    }
    const VkResult sub_res = wire_status(
        dev,
        QIV_VK_OP_vkQueueSubmit,
        [dev](qiv::gfx::VkWireWriter& w) {
            return w.write_pod<uint32_t>(0u) && w.write_pod<uint64_t>(dev->wait_idle_fence_id);
        });
    if (sub_res != VK_SUCCESS) {
        return sub_res;
    }
    const std::vector<uint64_t> fids = {dev->wait_idle_fence_id};
    const VkResult wait_res = wait_fences_impl(dev, fids, 1u, std::numeric_limits<uint64_t>::max());
    const VkResult rst_res = wire_status(
        dev,
        QIV_VK_OP_vkResetFences,
        [&](qiv::gfx::VkWireWriter& w) { return w.write_array<uint64_t>(fids); });
    return (wait_res != VK_SUCCESS) ? wait_res : rst_res;
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkQueueWaitIdle(VkQueue queue) {
    auto* q = reinterpret_cast<QivVkQueueObj*>(queue);
    if (q == nullptr || q->device == nullptr) {
        return VK_ERROR_DEVICE_LOST;
    }
    return qiv_vkDeviceWaitIdle(reinterpret_cast<VkDevice>(q->device));
}

VKAPI_ATTR void VKAPI_CALL qiv_vkDestroyDevice(
    VkDevice device,
    const VkAllocationCallbacks* /*pAllocator*/) {
    auto* dev = reinterpret_cast<QivVkDeviceObj*>(device);
    if (dev == nullptr) {
        return;
    }
    if (dev->conn.is_connected()) {
        (void)qiv_vkDeviceWaitIdle(device);
        if (dev->wait_idle_fence_id != 0ULL) {
            wire_destroy_id(dev, QIV_VK_OP_vkDestroyFence, from_wire_id<VkFence>(dev->wait_idle_fence_id));
            dev->wait_idle_fence_id = 0ULL;
        }
    }
    {
        std::lock_guard lock(dev->state_mutex);
        for (QivVkCmdBufferObj* cb : dev->live_cmd_buffers) {
            delete cb;
        }
        dev->live_cmd_buffers.clear();
        for (auto& kv : dev->memories) {
            if (kv.second != nullptr) {
                std::lock_guard mlock(kv.second->op_mutex);
                kv.second->release_mappings();
            }
        }
        dev->memories.clear();
        dev->buffers.clear();
        dev->images.clear();
        dev->swapchain_images.clear();
        dev->pipeline_caches.clear();
        dev->dsl_immutable_samplers.clear();
        dev->descriptor_set_to_dsl.clear();
        dev->descriptor_pool_to_sets.clear();
        dev->descriptor_templates.clear();
    }
    dev->private_data.clear();
    dev->tracker.reset();
    dev->conn.close();
    delete dev;
}

VKAPI_ATTR void VKAPI_CALL qiv_vkGetDeviceQueue(
    VkDevice device,
    uint32_t /*queueFamilyIndex*/,
    uint32_t /*queueIndex*/,
    VkQueue* pQueue) {
    auto* dev = reinterpret_cast<QivVkDeviceObj*>(device);
    if (dev != nullptr && pQueue != nullptr) {
        *pQueue = reinterpret_cast<VkQueue>(&dev->queue);
    }
}

VKAPI_ATTR void VKAPI_CALL qiv_vkGetDeviceQueue2(
    VkDevice device,
    const VkDeviceQueueInfo2* /*pQueueInfo*/,
    VkQueue* pQueue) {
    qiv_vkGetDeviceQueue(device, 0u, 0u, pQueue);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkGetDeviceGroupPeerMemoryFeatures(
    VkDevice /*device*/,
    uint32_t /*heapIndex*/,
    uint32_t localDeviceIndex,
    uint32_t remoteDeviceIndex,
    VkPeerMemoryFeatureFlags* pPeerMemoryFeatures) {
    if (pPeerMemoryFeatures != nullptr) {
        *pPeerMemoryFeatures = (localDeviceIndex == remoteDeviceIndex)
                                   ? (VK_PEER_MEMORY_FEATURE_COPY_SRC_BIT |
                                      VK_PEER_MEMORY_FEATURE_COPY_DST_BIT |
                                      VK_PEER_MEMORY_FEATURE_GENERIC_SRC_BIT |
                                      VK_PEER_MEMORY_FEATURE_GENERIC_DST_BIT)
                                   : 0u;
    }
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkQueueBindSparse(
    VkQueue /*queue*/,
    uint32_t /*bindInfoCount*/,
    const VkBindSparseInfo* /*pBindInfo*/,
    VkFence /*fence*/) {
    return VK_ERROR_FEATURE_NOT_PRESENT;
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkQueueSubmit(
    VkQueue queue,
    uint32_t submitCount,
    const VkSubmitInfo* pSubmits,
    VkFence fence) {
    auto* q = reinterpret_cast<QivVkQueueObj*>(queue);
    if (q == nullptr || q->device == nullptr) {
        return VK_ERROR_DEVICE_LOST;
    }
    QivVkDeviceObj* dev = q->device;
    if (submitCount > 0u && pSubmits == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    bool has_cmd_buffers = false;
    for (uint32_t i = 0u; i < submitCount; ++i) {
        const VkSubmitInfo& si = pSubmits[i];
        if ((si.waitSemaphoreCount > 0u &&
             (si.pWaitSemaphores == nullptr || si.pWaitDstStageMask == nullptr)) ||
            (si.commandBufferCount > 0u && si.pCommandBuffers == nullptr) ||
            (si.signalSemaphoreCount > 0u && si.pSignalSemaphores == nullptr)) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        if (si.commandBufferCount > 0u) {
            has_cmd_buffers = true;
        }
    }
    if (const VkResult up_res = sync_mapped_memory_before_submit(dev, has_cmd_buffers);
        up_res != VK_SUCCESS) {
        return up_res;
    }

    return wire_status(
        dev,
        QIV_VK_OP_vkQueueSubmit,
        [&](qiv::gfx::VkWireWriter& w) {
            if (!w.write_pod<uint32_t>(submitCount) || !w.write_pod<uint64_t>(to_wire_id(fence))) {
                return false;
            }
            for (uint32_t i = 0u; i < submitCount; ++i) {
                const VkSubmitInfo& si = pSubmits[i];
                if ((si.waitSemaphoreCount > 0u &&
                     (si.pWaitSemaphores == nullptr || si.pWaitDstStageMask == nullptr)) ||
                    (si.commandBufferCount > 0u && si.pCommandBuffers == nullptr) ||
                    (si.signalSemaphoreCount > 0u && si.pSignalSemaphores == nullptr)) {
                    return false;
                }
                std::vector<uint64_t> wait_sems;
                std::vector<uint32_t> wait_stages;
                wait_sems.reserve(si.waitSemaphoreCount);
                wait_stages.reserve(si.waitSemaphoreCount);
                for (uint32_t k = 0u; k < si.waitSemaphoreCount; ++k) {
                    wait_sems.push_back(to_wire_id(si.pWaitSemaphores[k]));
                    wait_stages.push_back(static_cast<uint32_t>(si.pWaitDstStageMask[k]));
                }
                std::vector<uint64_t> cb_ids;
                cb_ids.reserve(si.commandBufferCount);
                for (uint32_t k = 0u; k < si.commandBufferCount; ++k) {
                    cb_ids.push_back(resolve_cmd_buf_id(si.pCommandBuffers[k]));
                }
                std::vector<uint64_t> sig_sems;
                sig_sems.reserve(si.signalSemaphoreCount);
                for (uint32_t k = 0u; k < si.signalSemaphoreCount; ++k) {
                    sig_sems.push_back(to_wire_id(si.pSignalSemaphores[k]));
                }

                const auto* tl = find_pnext<VkTimelineSemaphoreSubmitInfo>(
                    si.pNext, VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO);
                const uint8_t has_tl = (tl != nullptr) ? 1u : 0u;
                if (!w.write_array<uint64_t>(wait_sems) ||
                    !w.write_array<uint32_t>(wait_stages) ||
                    !w.write_array<uint64_t>(cb_ids) ||
                    !w.write_array<uint64_t>(sig_sems) ||
                    !w.write_pod<uint8_t>(has_tl)) {
                    return false;
                }
                if (tl != nullptr) {
                    std::vector<uint64_t> w_vals(wait_sems.size(), 0ULL);
                    for (uint32_t k = 0u;
                         k < wait_sems.size() && tl->pWaitSemaphoreValues != nullptr &&
                         k < tl->waitSemaphoreValueCount;
                         ++k) {
                        w_vals[k] = tl->pWaitSemaphoreValues[k];
                    }
                    std::vector<uint64_t> s_vals(sig_sems.size(), 0ULL);
                    for (uint32_t k = 0u;
                         k < sig_sems.size() && tl->pSignalSemaphoreValues != nullptr &&
                         k < tl->signalSemaphoreValueCount;
                         ++k) {
                        s_vals[k] = tl->pSignalSemaphoreValues[k];
                    }
                    if (!w.write_array<uint64_t>(w_vals) || !w.write_array<uint64_t>(s_vals)) {
                        return false;
                    }
                }
            }
            return true;
        });
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkQueueSubmit2(
    VkQueue queue,
    uint32_t submitCount,
    const VkSubmitInfo2* pSubmits,
    VkFence fence) {
    auto* q = reinterpret_cast<QivVkQueueObj*>(queue);
    if (q == nullptr || q->device == nullptr) {
        return VK_ERROR_DEVICE_LOST;
    }
    QivVkDeviceObj* dev = q->device;
    if (submitCount > 0u && pSubmits == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    bool has_cmd_buffers = false;
    for (uint32_t i = 0u; i < submitCount; ++i) {
        const VkSubmitInfo2& si = pSubmits[i];
        if ((si.waitSemaphoreInfoCount > 0u && si.pWaitSemaphoreInfos == nullptr) ||
            (si.commandBufferInfoCount > 0u && si.pCommandBufferInfos == nullptr) ||
            (si.signalSemaphoreInfoCount > 0u && si.pSignalSemaphoreInfos == nullptr)) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        if (si.commandBufferInfoCount > 0u) {
            has_cmd_buffers = true;
        }
    }
    if (const VkResult up_res = sync_mapped_memory_before_submit(dev, has_cmd_buffers);
        up_res != VK_SUCCESS) {
        return up_res;
    }

    return wire_status(
        dev,
        QIV_VK_OP_vkQueueSubmit2,
        [&](qiv::gfx::VkWireWriter& w) {
            if (!w.write_pod<uint32_t>(submitCount) || !w.write_pod<uint64_t>(to_wire_id(fence))) {
                return false;
            }
            auto pack_sems = [](uint32_t count, const VkSemaphoreSubmitInfo* src,
                                std::vector<qiv::gfx::vk_wire::WireSemaphoreSubmitInfo>& dst) -> bool {
                if (count > 0u && src == nullptr) {
                    return false;
                }
                dst.reserve(count);
                for (uint32_t k = 0u; k < count; ++k) {
                    dst.push_back({
                        to_wire_id(src[k].semaphore),
                        src[k].value,
                        static_cast<uint64_t>(src[k].stageMask),
                        src[k].deviceIndex,
                        0u,
                    });
                }
                return true;
            };
            for (uint32_t i = 0u; i < submitCount; ++i) {
                const VkSubmitInfo2& si = pSubmits[i];
                std::vector<qiv::gfx::vk_wire::WireSemaphoreSubmitInfo> waits;
                std::vector<qiv::gfx::vk_wire::WireCommandBufferSubmitInfo> cbs;
                std::vector<qiv::gfx::vk_wire::WireSemaphoreSubmitInfo> sigs;
                if (!pack_sems(si.waitSemaphoreInfoCount, si.pWaitSemaphoreInfos, waits) ||
                    !pack_sems(si.signalSemaphoreInfoCount, si.pSignalSemaphoreInfos, sigs)) {
                    return false;
                }
                if (si.commandBufferInfoCount > 0u && si.pCommandBufferInfos == nullptr) {
                    return false;
                }
                cbs.reserve(si.commandBufferInfoCount);
                for (uint32_t k = 0u; k < si.commandBufferInfoCount; ++k) {
                    cbs.push_back({
                        resolve_cmd_buf_id(si.pCommandBufferInfos[k].commandBuffer),
                        si.pCommandBufferInfos[k].deviceMask,
                        0u,
                    });
                }
                if (!w.write_pod<uint32_t>(static_cast<uint32_t>(si.flags)) ||
                    !w.write_array<qiv::gfx::vk_wire::WireSemaphoreSubmitInfo>(waits) ||
                    !w.write_array<qiv::gfx::vk_wire::WireCommandBufferSubmitInfo>(cbs) ||
                    !w.write_array<qiv::gfx::vk_wire::WireSemaphoreSubmitInfo>(sigs)) {
                    return false;
                }
            }
            return true;
        });
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkCreateFence(
    VkDevice device,
    const VkFenceCreateInfo* pCreateInfo,
    const VkAllocationCallbacks* /*pAllocator*/,
    VkFence* pFence) {
    auto* dev = reinterpret_cast<QivVkDeviceObj*>(device);
    if (dev == nullptr || pCreateInfo == nullptr || pFence == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    return wire_create_handle(
        dev,
        QIV_VK_OP_vkCreateFence,
        [pCreateInfo](qiv::gfx::VkWireWriter& w) {
            return w.write_pod<uint32_t>(static_cast<uint32_t>(pCreateInfo->flags));
        },
        [pFence](uint64_t id) { *pFence = from_wire_id<VkFence>(id); });
}

VKAPI_ATTR void VKAPI_CALL qiv_vkDestroyFence(
    VkDevice device,
    VkFence fence,
    const VkAllocationCallbacks* /*pAllocator*/) {
    wire_destroy_id(reinterpret_cast<QivVkDeviceObj*>(device), QIV_VK_OP_vkDestroyFence, fence);
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkResetFences(
    VkDevice device,
    uint32_t fenceCount,
    const VkFence* pFences) {
    auto* dev = reinterpret_cast<QivVkDeviceObj*>(device);
    if (dev == nullptr || fenceCount == 0u || pFences == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    std::vector<uint64_t> ids;
    ids.reserve(fenceCount);
    for (uint32_t i = 0u; i < fenceCount; ++i) {
        ids.push_back(to_wire_id(pFences[i]));
    }
    return wire_status(dev, QIV_VK_OP_vkResetFences, [&ids](qiv::gfx::VkWireWriter& w) {
        return w.write_array<uint64_t>(ids);
    });
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkGetFenceStatus(VkDevice device, VkFence fence) {
    auto* dev = reinterpret_cast<QivVkDeviceObj*>(device);
    if (dev == nullptr || fence == VK_NULL_HANDLE) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    const VkResult res = wire_status(
        dev,
        QIV_VK_OP_vkGetFenceStatus,
        [fence](qiv::gfx::VkWireWriter& w) { return w.write_pod<uint64_t>(to_wire_id(fence)); });
    if (res == VK_SUCCESS) {
        sync_mapped_memory_after_gpu_wait(dev);
    }
    return res;
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkWaitForFences(
    VkDevice device,
    uint32_t fenceCount,
    const VkFence* pFences,
    VkBool32 waitAll,
    uint64_t timeout) {
    auto* dev = reinterpret_cast<QivVkDeviceObj*>(device);
    if (dev == nullptr || fenceCount == 0u || pFences == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    std::vector<uint64_t> ids;
    ids.reserve(fenceCount);
    for (uint32_t i = 0u; i < fenceCount; ++i) {
        ids.push_back(to_wire_id(pFences[i]));
    }
    return wait_fences_impl(dev, ids, (waitAll != VK_FALSE) ? 1u : 0u, timeout);
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkCreateSemaphore(
    VkDevice device,
    const VkSemaphoreCreateInfo* pCreateInfo,
    const VkAllocationCallbacks* /*pAllocator*/,
    VkSemaphore* pSemaphore) {
    auto* dev = reinterpret_cast<QivVkDeviceObj*>(device);
    if (dev == nullptr || pCreateInfo == nullptr || pSemaphore == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    uint32_t sem_type = static_cast<uint32_t>(VK_SEMAPHORE_TYPE_BINARY);
    uint64_t init_val = 0ULL;
    if (const auto* tci = find_pnext<VkSemaphoreTypeCreateInfo>(
            pCreateInfo->pNext, VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO);
        tci != nullptr) {
        sem_type = static_cast<uint32_t>(tci->semaphoreType);
        init_val = tci->initialValue;
    }
    return wire_create_handle(
        dev,
        QIV_VK_OP_vkCreateSemaphore,
        [pCreateInfo, sem_type, init_val](qiv::gfx::VkWireWriter& w) {
            return w.write_pod<uint32_t>(static_cast<uint32_t>(pCreateInfo->flags)) &&
                   w.write_pod<uint32_t>(sem_type) &&
                   w.write_pod<uint64_t>(init_val);
        },
        [pSemaphore](uint64_t id) { *pSemaphore = from_wire_id<VkSemaphore>(id); });
}

VKAPI_ATTR void VKAPI_CALL qiv_vkDestroySemaphore(
    VkDevice device,
    VkSemaphore semaphore,
    const VkAllocationCallbacks* /*pAllocator*/) {
    wire_destroy_id(
        reinterpret_cast<QivVkDeviceObj*>(device), QIV_VK_OP_vkDestroySemaphore, semaphore);
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkGetSemaphoreCounterValue(
    VkDevice device,
    VkSemaphore semaphore,
    uint64_t* pValue) {
    auto* dev = reinterpret_cast<QivVkDeviceObj*>(device);
    if (dev == nullptr || semaphore == VK_NULL_HANDLE || pValue == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    return wire_transact(
        dev,
        QIV_VK_OP_vkGetSemaphoreCounterValue,
        [semaphore](qiv::gfx::VkWireWriter& w) {
            return w.write_pod<uint64_t>(to_wire_id(semaphore));
        },
        [pValue](VkResult vres, qiv::gfx::VkWireReader& rr) {
            if (vres != VK_SUCCESS) {
                return true;
            }
            return rr.read_pod(*pValue) && rr.at_end();
        });
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkWaitSemaphores(
    VkDevice device,
    const VkSemaphoreWaitInfo* pWaitInfo,
    uint64_t timeout) {
    auto* dev = reinterpret_cast<QivVkDeviceObj*>(device);
    if (dev == nullptr || pWaitInfo == nullptr || pWaitInfo->semaphoreCount == 0u ||
        pWaitInfo->pSemaphores == nullptr || pWaitInfo->pValues == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    std::vector<uint64_t> sem_ids;
    std::vector<uint64_t> vals;
    sem_ids.reserve(pWaitInfo->semaphoreCount);
    vals.reserve(pWaitInfo->semaphoreCount);
    for (uint32_t i = 0u; i < pWaitInfo->semaphoreCount; ++i) {
        sem_ids.push_back(to_wire_id(pWaitInfo->pSemaphores[i]));
        vals.push_back(pWaitInfo->pValues[i]);
    }
    auto call_wire = [&](uint64_t slice_ns) -> VkResult {
        return wire_status(
            dev,
            QIV_VK_OP_vkWaitSemaphores,
            [&](qiv::gfx::VkWireWriter& w) {
                return w.write_pod<uint32_t>(static_cast<uint32_t>(pWaitInfo->flags)) &&
                       w.write_array<uint64_t>(sem_ids) &&
                       w.write_array<uint64_t>(vals) &&
                       w.write_pod<uint64_t>(slice_ns);
            });
    };

    if (timeout == 0ULL) {
        const VkResult r = call_wire(0ULL);
        if (r == VK_SUCCESS) {
            sync_mapped_memory_after_gpu_wait(dev);
        }
        return r;
    }
    const bool infinite = (timeout == std::numeric_limits<uint64_t>::max());
    const auto start = std::chrono::steady_clock::now();
    for (;;) {
        uint64_t slice = kWaitSliceNs;
        if (!infinite) {
            const auto now = std::chrono::steady_clock::now();
            const uint64_t elapsed = (now > start)
                ? static_cast<uint64_t>(
                      std::chrono::duration_cast<std::chrono::nanoseconds>(now - start).count())
                : 0ULL;
            if (elapsed >= timeout) {
                return VK_TIMEOUT;
            }
            slice = std::min<uint64_t>(slice, timeout - elapsed);
        }
        const VkResult res = call_wire(slice);
        if (res != VK_TIMEOUT) {
            if (res == VK_SUCCESS) {
                sync_mapped_memory_after_gpu_wait(dev);
            }
            return res;
        }
    }
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkSignalSemaphore(
    VkDevice device,
    const VkSemaphoreSignalInfo* pSignalInfo) {
    auto* dev = reinterpret_cast<QivVkDeviceObj*>(device);
    if (dev == nullptr || pSignalInfo == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    return wire_status(
        dev,
        QIV_VK_OP_vkSignalSemaphore,
        [pSignalInfo](qiv::gfx::VkWireWriter& w) {
            return w.write_pod<uint64_t>(to_wire_id(pSignalInfo->semaphore)) &&
                   w.write_pod<uint64_t>(pSignalInfo->value);
        });
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkCreateEvent(
    VkDevice device,
    const VkEventCreateInfo* pCreateInfo,
    const VkAllocationCallbacks* /*pAllocator*/,
    VkEvent* pEvent) {
    auto* dev = reinterpret_cast<QivVkDeviceObj*>(device);
    if (dev == nullptr || pCreateInfo == nullptr || pEvent == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    return wire_create_handle(
        dev,
        QIV_VK_OP_vkCreateEvent,
        [pCreateInfo](qiv::gfx::VkWireWriter& w) {
            return w.write_pod<uint32_t>(static_cast<uint32_t>(pCreateInfo->flags));
        },
        [pEvent](uint64_t id) { *pEvent = from_wire_id<VkEvent>(id); });
}

VKAPI_ATTR void VKAPI_CALL qiv_vkDestroyEvent(
    VkDevice device,
    VkEvent event,
    const VkAllocationCallbacks* /*pAllocator*/) {
    wire_destroy_id(reinterpret_cast<QivVkDeviceObj*>(device), QIV_VK_OP_vkDestroyEvent, event);
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkGetEventStatus(VkDevice device, VkEvent event) {
    return wire_status(
        reinterpret_cast<QivVkDeviceObj*>(device),
        QIV_VK_OP_vkGetEventStatus,
        [event](qiv::gfx::VkWireWriter& w) { return w.write_pod<uint64_t>(to_wire_id(event)); });
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkSetEvent(VkDevice device, VkEvent event) {
    return wire_status(
        reinterpret_cast<QivVkDeviceObj*>(device),
        QIV_VK_OP_vkSetEvent,
        [event](qiv::gfx::VkWireWriter& w) { return w.write_pod<uint64_t>(to_wire_id(event)); });
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkResetEvent(VkDevice device, VkEvent event) {
    return wire_status(
        reinterpret_cast<QivVkDeviceObj*>(device),
        QIV_VK_OP_vkResetEvent,
        [event](qiv::gfx::VkWireWriter& w) { return w.write_pod<uint64_t>(to_wire_id(event)); });
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkCreateQueryPool(
    VkDevice device,
    const VkQueryPoolCreateInfo* pCreateInfo,
    const VkAllocationCallbacks* /*pAllocator*/,
    VkQueryPool* pQueryPool) {
    auto* dev = reinterpret_cast<QivVkDeviceObj*>(device);
    if (dev == nullptr || pCreateInfo == nullptr || pQueryPool == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    return wire_create_handle(
        dev,
        QIV_VK_OP_vkCreateQueryPool,
        [pCreateInfo](qiv::gfx::VkWireWriter& w) {
            return w.write_pod<uint32_t>(static_cast<uint32_t>(pCreateInfo->flags)) &&
                   w.write_pod<uint32_t>(static_cast<uint32_t>(pCreateInfo->queryType)) &&
                   w.write_pod<uint32_t>(pCreateInfo->queryCount) &&
                   w.write_pod<uint32_t>(static_cast<uint32_t>(pCreateInfo->pipelineStatistics));
        },
        [pQueryPool](uint64_t id) { *pQueryPool = from_wire_id<VkQueryPool>(id); });
}

VKAPI_ATTR void VKAPI_CALL qiv_vkDestroyQueryPool(
    VkDevice device,
    VkQueryPool queryPool,
    const VkAllocationCallbacks* /*pAllocator*/) {
    wire_destroy_id(
        reinterpret_cast<QivVkDeviceObj*>(device), QIV_VK_OP_vkDestroyQueryPool, queryPool);
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkGetQueryPoolResults(
    VkDevice device,
    VkQueryPool queryPool,
    uint32_t firstQuery,
    uint32_t queryCount,
    size_t dataSize,
    void* pData,
    VkDeviceSize stride,
    VkQueryResultFlags flags) {
    auto* dev = reinterpret_cast<QivVkDeviceObj*>(device);
    if (dev == nullptr || queryPool == VK_NULL_HANDLE || (dataSize > 0u && pData == nullptr)) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    return wire_transact(
        dev,
        QIV_VK_OP_vkGetQueryPoolResults,
        [&](qiv::gfx::VkWireWriter& w) {
            return w.write_pod<uint64_t>(to_wire_id(queryPool)) &&
                   w.write_pod<uint32_t>(firstQuery) &&
                   w.write_pod<uint32_t>(queryCount) &&
                   w.write_pod<uint64_t>(static_cast<uint64_t>(dataSize)) &&
                   w.write_pod<uint64_t>(static_cast<uint64_t>(stride)) &&
                   w.write_pod<uint32_t>(static_cast<uint32_t>(flags));
        },
        [pData, dataSize](VkResult vres, qiv::gfx::VkWireReader& rr) {
            if (vres != VK_SUCCESS && vres != VK_NOT_READY) {
                return true;
            }
            std::span<const uint8_t> bytes;
            if (!rr.read_bytes(bytes, qiv::gfx::kMaxVkReplyPayloadBytes) || !rr.at_end()) {
                return false;
            }
            if (bytes.size() > dataSize) {
                return false;
            }
            if (!bytes.empty() && pData != nullptr) {
                std::memcpy(pData, bytes.data(), bytes.size());
            }
            return true;
        });
}

VKAPI_ATTR void VKAPI_CALL qiv_vkResetQueryPool(
    VkDevice device,
    VkQueryPool queryPool,
    uint32_t firstQuery,
    uint32_t queryCount) {
    (void)wire_status(
        reinterpret_cast<QivVkDeviceObj*>(device),
        QIV_VK_OP_vkResetQueryPool,
        [&](qiv::gfx::VkWireWriter& w) {
            return w.write_pod<uint64_t>(to_wire_id(queryPool)) &&
                   w.write_pod<uint32_t>(firstQuery) &&
                   w.write_pod<uint32_t>(queryCount);
        });
}

// =========================================================================
// Memory, Buffers, Images, Views & Samplers
// =========================================================================

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkAllocateMemory(
    VkDevice device,
    const VkMemoryAllocateInfo* pAllocateInfo,
    const VkAllocationCallbacks* /*pAllocator*/,
    VkDeviceMemory* pMemory) {
    auto* dev = reinterpret_cast<QivVkDeviceObj*>(device);
    if (dev == nullptr || pAllocateInfo == nullptr || pMemory == nullptr ||
        pAllocateInfo->allocationSize == 0ULL || pAllocateInfo->memoryTypeIndex > 1u) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    uint32_t ded_type = 0u;
    uint64_t ded_handle = 0ULL;
    if (const auto* ded = find_pnext<VkMemoryDedicatedAllocateInfo>(
            pAllocateInfo->pNext, VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO);
        ded != nullptr) {
        if (ded->buffer != VK_NULL_HANDLE) {
            ded_type = 1u;
            ded_handle = to_wire_id(ded->buffer);
        } else if (ded->image != VK_NULL_HANDLE) {
            ded_type = 2u;
            ded_handle = to_wire_id(ded->image);
        }
    }

    uint64_t id = 0ULL;
    const VkResult res = wire_create_handle(
        dev,
        QIV_VK_OP_vkAllocateMemory,
        [pAllocateInfo, ded_type, ded_handle](qiv::gfx::VkWireWriter& w) {
            return w.write_pod<uint64_t>(pAllocateInfo->allocationSize) &&
                   w.write_pod<uint32_t>(pAllocateInfo->memoryTypeIndex) &&
                   w.write_pod<uint32_t>(ded_type) &&
                   w.write_pod<uint64_t>(ded_handle);
        },
        [&id](uint64_t out_id) { id = out_id; });
    if (res != VK_SUCCESS) {
        return res;
    }

    if (pAllocateInfo->memoryTypeIndex == 1u) {
        auto entry = std::make_shared<ShadowMemoryEntry>();
        entry->mem_id = id;
        entry->alloc_size = pAllocateInfo->allocationSize;
        entry->mem_type_index = pAllocateInfo->memoryTypeIndex;
        std::lock_guard lock(dev->state_mutex);
        dev->memories[id] = std::move(entry);
    }
    *pMemory = from_wire_id<VkDeviceMemory>(id);
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL qiv_vkFreeMemory(
    VkDevice device,
    VkDeviceMemory memory,
    const VkAllocationCallbacks* /*pAllocator*/) {
    auto* dev = reinterpret_cast<QivVkDeviceObj*>(device);
    if (dev == nullptr || memory == VK_NULL_HANDLE) {
        return;
    }
    const uint64_t id = to_wire_id(memory);
    std::shared_ptr<ShadowMemoryEntry> removed;
    {
        std::lock_guard lock(dev->state_mutex);
        if (const auto it = dev->memories.find(id); it != dev->memories.end()) {
            removed = std::move(it->second);
            dev->memories.erase(it);
        }
    }
    if (removed != nullptr) {
        std::lock_guard mlock(removed->op_mutex);
        removed->release_mappings();
    }
    wire_destroy_id(dev, QIV_VK_OP_vkFreeMemory, memory);
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkMapMemory(
    VkDevice device,
    VkDeviceMemory memory,
    VkDeviceSize offset,
    VkDeviceSize size,
    VkMemoryMapFlags /*flags*/,
    void** ppData) {
    auto* dev = reinterpret_cast<QivVkDeviceObj*>(device);
    if (dev == nullptr || ppData == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    auto mem = lookup_memory(dev, memory);
    if (mem == nullptr || mem->mem_type_index != 1u) {
        return VK_ERROR_MEMORY_MAP_FAILED;
    }
    std::lock_guard mlock(mem->op_mutex);
    if (mem->mapped || offset >= mem->alloc_size ||
        mem->alloc_size > static_cast<uint64_t>(std::numeric_limits<size_t>::max())) {
        return VK_ERROR_MEMORY_MAP_FAILED;
    }
    const uint64_t actual_size =
        (size == VK_WHOLE_SIZE) ? (mem->alloc_size - offset) : static_cast<uint64_t>(size);
    if (actual_size == 0ULL || actual_size > mem->alloc_size - offset) {
        return VK_ERROR_MEMORY_MAP_FAILED;
    }

    if (mem->shadow_base == nullptr) {
        void* sh = ::mmap(
            nullptr,
            static_cast<size_t>(mem->alloc_size),
            PROT_READ | PROT_WRITE,
            MAP_PRIVATE | MAP_ANONYMOUS,
            -1,
            0);
        if (sh == MAP_FAILED) {
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }
        mem->shadow_base = static_cast<uint8_t*>(sh);
    }
    if (mem->mirror_base == nullptr) {
        void* mi = ::mmap(
            nullptr,
            static_cast<size_t>(mem->alloc_size),
            PROT_READ | PROT_WRITE,
            MAP_PRIVATE | MAP_ANONYMOUS,
            -1,
            0);
        if (mi == MAP_FAILED) {
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }
        mem->mirror_base = static_cast<uint8_t*>(mi);
    }
    if (mem->page_synced.empty()) {
        const size_t num_pages =
            static_cast<size_t>((mem->alloc_size + kShadowPageBytes - 1ULL) / kShadowPageBytes);
        mem->page_synced.assign(num_pages, 0u);
    }

    const uint64_t map_end = offset + actual_size;
    for (auto& r : mem->gpu_writable_ranges) {
        if (!r.gpu_dirty || r.size == 0ULL) {
            continue;
        }
        const uint64_t lo = std::max<uint64_t>(offset, r.offset);
        const uint64_t hi = std::min<uint64_t>(map_end, r.offset + r.size);
        if (lo < hi) {
            const VkResult dl_res =
                download_shadow_span_chunked(dev, *mem, lo, hi - lo, /*overwrite_cpu_dirty=*/false);
            if (dl_res != VK_SUCCESS) {
                return dl_res;
            }
            if (offset <= r.offset && map_end >= r.offset + r.size) {
                r.gpu_dirty = false;
            }
        }
    }

    mem->mapped = true;
    mem->map_offset = offset;
    mem->map_size = actual_size;
    *ppData = mem->shadow_base + offset;
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL qiv_vkUnmapMemory(VkDevice device, VkDeviceMemory memory) {
    auto* dev = reinterpret_cast<QivVkDeviceObj*>(device);
    auto mem = lookup_memory(dev, memory);
    if (mem == nullptr) {
        return;
    }
    std::lock_guard mlock(mem->op_mutex);
    if (!mem->mapped) {
        return;
    }
    (void)sync_shadow_upload_locked(
        dev, *mem, mem->map_offset, mem->map_size, /*force_full=*/false);
    mem->mapped = false;
    mem->map_offset = 0ULL;
    mem->map_size = 0ULL;
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkFlushMappedMemoryRanges(
    VkDevice device,
    uint32_t memoryRangeCount,
    const VkMappedMemoryRange* pMemoryRanges) {
    auto* dev = reinterpret_cast<QivVkDeviceObj*>(device);
    if (dev == nullptr || (memoryRangeCount > 0u && pMemoryRanges == nullptr)) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    for (uint32_t i = 0u; i < memoryRangeCount; ++i) {
        const VkMappedMemoryRange& mr = pMemoryRanges[i];
        auto mem = lookup_memory(dev, mr.memory);
        if (mem == nullptr) {
            continue;
        }
        std::lock_guard mlock(mem->op_mutex);
        if (mr.offset >= mem->alloc_size) {
            return VK_ERROR_MEMORY_MAP_FAILED;
        }
        const uint64_t sz = (mr.size == VK_WHOLE_SIZE)
                                ? (mem->alloc_size - mr.offset)
                                : static_cast<uint64_t>(mr.size);
        if (sz > mem->alloc_size - mr.offset) {
            return VK_ERROR_MEMORY_MAP_FAILED;
        }
        const VkResult res = sync_shadow_upload_locked(dev, *mem, mr.offset, sz, /*force_full=*/false);
        if (res != VK_SUCCESS) {
            return res;
        }
    }
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkInvalidateMappedMemoryRanges(
    VkDevice device,
    uint32_t memoryRangeCount,
    const VkMappedMemoryRange* pMemoryRanges) {
    auto* dev = reinterpret_cast<QivVkDeviceObj*>(device);
    if (dev == nullptr || (memoryRangeCount > 0u && pMemoryRanges == nullptr)) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    for (uint32_t i = 0u; i < memoryRangeCount; ++i) {
        const VkMappedMemoryRange& mr = pMemoryRanges[i];
        auto mem = lookup_memory(dev, mr.memory);
        if (mem == nullptr) {
            continue;
        }
        std::lock_guard mlock(mem->op_mutex);
        if (mr.offset >= mem->alloc_size) {
            return VK_ERROR_MEMORY_MAP_FAILED;
        }
        const uint64_t sz = (mr.size == VK_WHOLE_SIZE)
                                ? (mem->alloc_size - mr.offset)
                                : static_cast<uint64_t>(mr.size);
        if (sz > mem->alloc_size - mr.offset) {
            return VK_ERROR_MEMORY_MAP_FAILED;
        }
        const VkResult res =
            download_shadow_span_chunked(dev, *mem, mr.offset, sz, /*overwrite_cpu_dirty=*/true);
        if (res != VK_SUCCESS) {
            return res;
        }
        const uint64_t end = mr.offset + sz;
        for (auto& r : mem->gpu_writable_ranges) {
            if (mr.offset <= r.offset && end >= r.offset + r.size) {
                r.gpu_dirty = false;
            }
        }
    }
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL qiv_vkGetDeviceMemoryCommitment(
    VkDevice device,
    VkDeviceMemory memory,
    VkDeviceSize* pCommittedMemoryInBytes) {
    if (pCommittedMemoryInBytes == nullptr) {
        return;
    }
    auto mem = lookup_memory(reinterpret_cast<QivVkDeviceObj*>(device), memory);
    *pCommittedMemoryInBytes = (mem != nullptr) ? mem->alloc_size : 0ULL;
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkCreateBuffer(
    VkDevice device,
    const VkBufferCreateInfo* pCreateInfo,
    const VkAllocationCallbacks* /*pAllocator*/,
    VkBuffer* pBuffer) {
    auto* dev = reinterpret_cast<QivVkDeviceObj*>(device);
    if (dev == nullptr || pCreateInfo == nullptr || pBuffer == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    uint64_t id = 0ULL;
    const VkResult res = wire_create_handle(
        dev,
        QIV_VK_OP_vkCreateBuffer,
        [pCreateInfo](qiv::gfx::VkWireWriter& w) {
            if (!w.write_pod<uint32_t>(static_cast<uint32_t>(pCreateInfo->flags)) ||
                !w.write_pod<uint32_t>(static_cast<uint32_t>(pCreateInfo->usage)) ||
                !w.write_pod<uint64_t>(pCreateInfo->size) ||
                !w.write_pod<uint32_t>(static_cast<uint32_t>(pCreateInfo->sharingMode)) ||
                !w.write_pod<uint32_t>(pCreateInfo->queueFamilyIndexCount)) {
                return false;
            }
            for (uint32_t i = 0u; i < pCreateInfo->queueFamilyIndexCount; ++i) {
                const uint32_t qf =
                    (pCreateInfo->pQueueFamilyIndices != nullptr) ? pCreateInfo->pQueueFamilyIndices[i] : 0u;
                if (!w.write_pod<uint32_t>(qf)) {
                    return false;
                }
            }
            return true;
        },
        [&id](uint64_t out_id) { id = out_id; });
    if (res != VK_SUCCESS) {
        return res;
    }
    {
        std::lock_guard lock(dev->state_mutex);
        dev->buffers[id] = TrackedBufferInfo{
            .size = pCreateInfo->size,
            .usage = static_cast<uint32_t>(pCreateInfo->usage),
        };
    }
    *pBuffer = from_wire_id<VkBuffer>(id);
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL qiv_vkDestroyBuffer(
    VkDevice device,
    VkBuffer buffer,
    const VkAllocationCallbacks* /*pAllocator*/) {
    auto* dev = reinterpret_cast<QivVkDeviceObj*>(device);
    if (dev == nullptr || buffer == VK_NULL_HANDLE) {
        return;
    }
    const uint64_t id = to_wire_id(buffer);
    std::shared_ptr<ShadowMemoryEntry> bound_mem;
    {
        std::lock_guard lock(dev->state_mutex);
        if (const auto it = dev->buffers.find(id); it != dev->buffers.end()) {
            if (it->second.bound_mem_id != 0ULL) {
                if (const auto mit = dev->memories.find(it->second.bound_mem_id);
                    mit != dev->memories.end()) {
                    bound_mem = mit->second;
                }
            }
            dev->buffers.erase(it);
        }
    }
    if (bound_mem != nullptr) {
        std::lock_guard mlock(bound_mem->op_mutex);
        std::erase_if(
            bound_mem->gpu_writable_ranges,
            [id](const GpuWritableRange& r) { return r.resource_id == id; });
    }
    wire_destroy_id(dev, QIV_VK_OP_vkDestroyBuffer, buffer);
}

[[nodiscard]] VkResult read_mem_reqs_reply(
    QivVkDeviceObj* dev,
    uint32_t opcode,
    uint64_t resource_id,
    VkMemoryRequirements* out_reqs,
    void* out_pnext) {
    return wire_transact(
        dev,
        opcode,
        [resource_id](qiv::gfx::VkWireWriter& w) { return w.write_pod<uint64_t>(resource_id); },
        [&](VkResult vres, qiv::gfx::VkWireReader& rr) {
            if (vres != VK_SUCCESS) {
                return true;
            }
            uint64_t size = 0ULL;
            uint64_t align = 0ULL;
            uint32_t bits = 0u;
            uint32_t pref_ded = 0u;
            uint32_t req_ded = 0u;
            uint32_t reserved = 0u;
            if (!rr.read_pod(size) || !rr.read_pod(align) || !rr.read_pod(bits) ||
                !rr.read_pod(pref_ded) || !rr.read_pod(req_ded) || !rr.read_pod(reserved) ||
                !rr.at_end()) {
                return false;
            }
            out_reqs->size = size;
            out_reqs->alignment = align;
            out_reqs->memoryTypeBits = bits;
            for (auto* next = static_cast<VkBaseOutStructure*>(out_pnext);
                 next != nullptr;
                 next = next->pNext) {
                if (next->sType == VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS) {
                    auto* dr = reinterpret_cast<VkMemoryDedicatedRequirements*>(next);
                    dr->prefersDedicatedAllocation = (pref_ded != 0u) ? VK_TRUE : VK_FALSE;
                    dr->requiresDedicatedAllocation = (req_ded != 0u) ? VK_TRUE : VK_FALSE;
                }
            }
            return true;
        });
}

VKAPI_ATTR void VKAPI_CALL qiv_vkGetBufferMemoryRequirements(
    VkDevice device,
    VkBuffer buffer,
    VkMemoryRequirements* pMemoryRequirements) {
    if (pMemoryRequirements == nullptr) {
        return;
    }
    std::memset(pMemoryRequirements, 0, sizeof(*pMemoryRequirements));
    (void)read_mem_reqs_reply(
        reinterpret_cast<QivVkDeviceObj*>(device),
        QIV_VK_OP_vkGetBufferMemoryRequirements,
        to_wire_id(buffer),
        pMemoryRequirements,
        nullptr);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkGetBufferMemoryRequirements2(
    VkDevice device,
    const VkBufferMemoryRequirementsInfo2* pInfo,
    VkMemoryRequirements2* pMemoryRequirements) {
    if (pInfo == nullptr || pMemoryRequirements == nullptr) {
        return;
    }
    pMemoryRequirements->memoryRequirements = {};
    (void)read_mem_reqs_reply(
        reinterpret_cast<QivVkDeviceObj*>(device),
        QIV_VK_OP_vkGetBufferMemoryRequirements2,
        to_wire_id(pInfo->buffer),
        &pMemoryRequirements->memoryRequirements,
        pMemoryRequirements->pNext);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkGetDeviceBufferMemoryRequirements(
    VkDevice device,
    const VkDeviceBufferMemoryRequirements* pInfo,
    VkMemoryRequirements2* pMemoryRequirements) {
    if (pInfo == nullptr || pInfo->pCreateInfo == nullptr || pMemoryRequirements == nullptr) {
        return;
    }
    VkBufferCreateInfo tmp_ci = *pInfo->pCreateInfo;
    if (tmp_ci.usage == 0u) {
        tmp_ci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    }
    if (tmp_ci.size == 0ULL) {
        tmp_ci.size = 4ULL;
    }
    VkBuffer tmp_buf = VK_NULL_HANDLE;
    if (qiv_vkCreateBuffer(device, &tmp_ci, nullptr, &tmp_buf) != VK_SUCCESS ||
        tmp_buf == VK_NULL_HANDLE) {
        pMemoryRequirements->memoryRequirements = {};
        return;
    }
    VkBufferMemoryRequirementsInfo2 req_info{
        VK_STRUCTURE_TYPE_BUFFER_MEMORY_REQUIREMENTS_INFO_2,
        nullptr,
        tmp_buf,
    };
    qiv_vkGetBufferMemoryRequirements2(device, &req_info, pMemoryRequirements);
    qiv_vkDestroyBuffer(device, tmp_buf, nullptr);
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkBindBufferMemory2(
    VkDevice device,
    uint32_t bindInfoCount,
    const VkBindBufferMemoryInfo* pBindInfos) {
    auto* dev = reinterpret_cast<QivVkDeviceObj*>(device);
    if (dev == nullptr || (bindInfoCount > 0u && pBindInfos == nullptr)) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (bindInfoCount == 0u) {
        return VK_SUCCESS;
    }
    std::vector<qiv::gfx::vk_wire::WireBindMemoryEntry> entries;
    entries.reserve(bindInfoCount);
    for (uint32_t i = 0u; i < bindInfoCount; ++i) {
        entries.push_back({
            to_wire_id(pBindInfos[i].buffer),
            to_wire_id(pBindInfos[i].memory),
            pBindInfos[i].memoryOffset,
        });
    }
    const VkResult res = wire_status(
        dev,
        QIV_VK_OP_vkBindBufferMemory2,
        [&entries](qiv::gfx::VkWireWriter& w) {
            return w.write_array<qiv::gfx::vk_wire::WireBindMemoryEntry>(entries);
        });
    if (res != VK_SUCCESS) {
        return res;
    }

    for (const auto& e : entries) {
        TrackedBufferInfo binfo{};
        std::shared_ptr<ShadowMemoryEntry> mem;
        {
            std::lock_guard lock(dev->state_mutex);
            if (const auto bit = dev->buffers.find(e.resource_id); bit != dev->buffers.end()) {
                bit->second.bound_mem_id = e.memory_id;
                bit->second.bound_offset = e.memory_offset;
                binfo = bit->second;
            }
            if (const auto mit = dev->memories.find(e.memory_id); mit != dev->memories.end()) {
                mem = mit->second;
            }
        }
        if (mem != nullptr && mem->mem_type_index == 1u &&
            is_gpu_writable_buffer_usage(binfo.usage) && binfo.size > 0ULL) {
            std::lock_guard mlock(mem->op_mutex);
            mem->gpu_writable_ranges.push_back(GpuWritableRange{
                .resource_id = e.resource_id,
                .offset = e.memory_offset,
                .size = binfo.size,
                .gpu_dirty = false,
            });
        }
    }
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkBindBufferMemory(
    VkDevice device,
    VkBuffer buffer,
    VkDeviceMemory memory,
    VkDeviceSize memoryOffset) {
    VkBindBufferMemoryInfo info{
        VK_STRUCTURE_TYPE_BIND_BUFFER_MEMORY_INFO,
        nullptr,
        buffer,
        memory,
        memoryOffset,
    };
    return qiv_vkBindBufferMemory2(device, 1u, &info);
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkCreateBufferView(
    VkDevice device,
    const VkBufferViewCreateInfo* pCreateInfo,
    const VkAllocationCallbacks* /*pAllocator*/,
    VkBufferView* pView) {
    auto* dev = reinterpret_cast<QivVkDeviceObj*>(device);
    if (dev == nullptr || pCreateInfo == nullptr || pView == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    return wire_create_handle(
        dev,
        QIV_VK_OP_vkCreateBufferView,
        [pCreateInfo](qiv::gfx::VkWireWriter& w) {
            return w.write_pod<uint32_t>(static_cast<uint32_t>(pCreateInfo->flags)) &&
                   w.write_pod<uint32_t>(static_cast<uint32_t>(pCreateInfo->format)) &&
                   w.write_pod<uint64_t>(to_wire_id(pCreateInfo->buffer)) &&
                   w.write_pod<uint64_t>(pCreateInfo->offset) &&
                   w.write_pod<uint64_t>(pCreateInfo->range);
        },
        [pView](uint64_t id) { *pView = from_wire_id<VkBufferView>(id); });
}

VKAPI_ATTR void VKAPI_CALL qiv_vkDestroyBufferView(
    VkDevice device,
    VkBufferView bufferView,
    const VkAllocationCallbacks* /*pAllocator*/) {
    wire_destroy_id(
        reinterpret_cast<QivVkDeviceObj*>(device), QIV_VK_OP_vkDestroyBufferView, bufferView);
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkCreateImage(
    VkDevice device,
    const VkImageCreateInfo* pCreateInfo,
    const VkAllocationCallbacks* /*pAllocator*/,
    VkImage* pImage) {
    auto* dev = reinterpret_cast<QivVkDeviceObj*>(device);
    if (dev == nullptr || pCreateInfo == nullptr || pImage == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (const auto* nb = find_pnext<VkNativeBufferANDROID>(
            pCreateInfo->pNext, VK_STRUCTURE_TYPE_NATIVE_BUFFER_ANDROID);
        nb != nullptr) {
        uint32_t host_cb = 0u;
        if (!unpack_android_gralloc_handle(nb, host_cb)) {
            return VK_ERROR_INVALID_EXTERNAL_HANDLE;
        }
        uint64_t image_id = 0ULL;
        const VkResult res = wire_transact(
            dev,
            QIV_VK_OP_QIV_BIND_ANDROID_COLOR_BUFFER,
            [&](qiv::gfx::VkWireWriter& w) {
                return w.write_pod<uint32_t>(host_cb) &&
                       w.write_pod<uint32_t>(static_cast<uint32_t>(pCreateInfo->format)) &&
                       w.write_pod<uint32_t>(static_cast<uint32_t>(pCreateInfo->usage)) &&
                       w.write_pod<uint32_t>(0u);
            },
            [&image_id](VkResult vres, qiv::gfx::VkWireReader& rr) {
                if (vres != VK_SUCCESS) {
                    return true;
                }
                uint32_t ow = 0u;
                uint32_t oh = 0u;
                return rr.read_pod(image_id) && rr.read_pod(ow) && rr.read_pod(oh) &&
                       rr.at_end() && image_id != 0ULL;
            });
        if (res != VK_SUCCESS) {
            return res;
        }
        {
            std::lock_guard lock(dev->state_mutex);
            dev->images[image_id] = TrackedImageInfo{
                .format = static_cast<uint32_t>(pCreateInfo->format),
                .tiling = static_cast<uint32_t>(pCreateInfo->tiling),
                .usage = static_cast<uint32_t>(pCreateInfo->usage),
                .extent = pCreateInfo->extent,
                .is_swapchain = true,
            };
            dev->swapchain_images.insert(image_id);
        }
        *pImage = from_wire_id<VkImage>(image_id);
        return VK_SUCCESS;
    }

    uint64_t id = 0ULL;
    const VkResult res = wire_transact(
        dev,
        QIV_VK_OP_vkCreateImage,
        [pCreateInfo](qiv::gfx::VkWireWriter& w) {
            if (!w.write_pod<uint32_t>(static_cast<uint32_t>(pCreateInfo->flags)) ||
                !w.write_pod<uint32_t>(static_cast<uint32_t>(pCreateInfo->imageType)) ||
                !w.write_pod<uint32_t>(static_cast<uint32_t>(pCreateInfo->format)) ||
                !w.write_pod<uint32_t>(pCreateInfo->extent.width) ||
                !w.write_pod<uint32_t>(pCreateInfo->extent.height) ||
                !w.write_pod<uint32_t>(pCreateInfo->extent.depth) ||
                !w.write_pod<uint32_t>(pCreateInfo->mipLevels) ||
                !w.write_pod<uint32_t>(pCreateInfo->arrayLayers) ||
                !w.write_pod<uint32_t>(static_cast<uint32_t>(pCreateInfo->samples)) ||
                !w.write_pod<uint32_t>(static_cast<uint32_t>(pCreateInfo->tiling)) ||
                !w.write_pod<uint32_t>(static_cast<uint32_t>(pCreateInfo->usage)) ||
                !w.write_pod<uint32_t>(static_cast<uint32_t>(pCreateInfo->sharingMode)) ||
                !w.write_pod<uint32_t>(static_cast<uint32_t>(pCreateInfo->initialLayout)) ||
                !w.write_pod<uint32_t>(pCreateInfo->queueFamilyIndexCount)) {
                return false;
            }
            for (uint32_t i = 0u; i < pCreateInfo->queueFamilyIndexCount; ++i) {
                const uint32_t qf =
                    (pCreateInfo->pQueueFamilyIndices != nullptr) ? pCreateInfo->pQueueFamilyIndices[i] : 0u;
                if (!w.write_pod<uint32_t>(qf)) {
                    return false;
                }
            }
            return true;
        },
        [&id](VkResult vres, qiv::gfx::VkWireReader& rr) {
            if (vres != VK_SUCCESS) {
                return true;
            }
            uint32_t host_fmt = 0u;
            uint32_t is_tc = 0u;
            return rr.read_pod(id) && rr.read_pod(host_fmt) && rr.read_pod(is_tc) &&
                   rr.at_end() && id != 0ULL;
        });
    if (res != VK_SUCCESS) {
        return res;
    }
    {
        std::lock_guard lock(dev->state_mutex);
        dev->images[id] = TrackedImageInfo{
            .format = static_cast<uint32_t>(pCreateInfo->format),
            .tiling = static_cast<uint32_t>(pCreateInfo->tiling),
            .usage = static_cast<uint32_t>(pCreateInfo->usage),
            .extent = pCreateInfo->extent,
            .is_swapchain = false,
        };
    }
    *pImage = from_wire_id<VkImage>(id);
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL qiv_vkDestroyImage(
    VkDevice device,
    VkImage image,
    const VkAllocationCallbacks* /*pAllocator*/) {
    auto* dev = reinterpret_cast<QivVkDeviceObj*>(device);
    if (dev == nullptr || image == VK_NULL_HANDLE) {
        return;
    }
    const uint64_t id = to_wire_id(image);
    std::shared_ptr<ShadowMemoryEntry> bound_mem;
    {
        std::lock_guard lock(dev->state_mutex);
        dev->swapchain_images.erase(id);
        if (const auto it = dev->images.find(id); it != dev->images.end()) {
            if (it->second.bound_mem_id != 0ULL) {
                if (const auto mit = dev->memories.find(it->second.bound_mem_id);
                    mit != dev->memories.end()) {
                    bound_mem = mit->second;
                }
            }
            dev->images.erase(it);
        }
    }
    if (bound_mem != nullptr) {
        std::lock_guard mlock(bound_mem->op_mutex);
        std::erase_if(
            bound_mem->gpu_writable_ranges,
            [id](const GpuWritableRange& r) { return r.resource_id == id; });
    }
    wire_destroy_id(dev, QIV_VK_OP_vkDestroyImage, image);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkGetImageMemoryRequirements(
    VkDevice device,
    VkImage image,
    VkMemoryRequirements* pMemoryRequirements) {
    if (pMemoryRequirements == nullptr) {
        return;
    }
    std::memset(pMemoryRequirements, 0, sizeof(*pMemoryRequirements));
    (void)read_mem_reqs_reply(
        reinterpret_cast<QivVkDeviceObj*>(device),
        QIV_VK_OP_vkGetImageMemoryRequirements,
        to_wire_id(image),
        pMemoryRequirements,
        nullptr);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkGetImageMemoryRequirements2(
    VkDevice device,
    const VkImageMemoryRequirementsInfo2* pInfo,
    VkMemoryRequirements2* pMemoryRequirements) {
    if (pInfo == nullptr || pMemoryRequirements == nullptr) {
        return;
    }
    pMemoryRequirements->memoryRequirements = {};
    (void)read_mem_reqs_reply(
        reinterpret_cast<QivVkDeviceObj*>(device),
        QIV_VK_OP_vkGetImageMemoryRequirements2,
        to_wire_id(pInfo->image),
        &pMemoryRequirements->memoryRequirements,
        pMemoryRequirements->pNext);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkGetDeviceImageMemoryRequirements(
    VkDevice device,
    const VkDeviceImageMemoryRequirements* pInfo,
    VkMemoryRequirements2* pMemoryRequirements) {
    if (pInfo == nullptr || pInfo->pCreateInfo == nullptr || pMemoryRequirements == nullptr) {
        return;
    }
    VkImageCreateInfo tmp_ci = *pInfo->pCreateInfo;
    if (tmp_ci.usage == 0u) {
        tmp_ci.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    }
    VkImage tmp_img = VK_NULL_HANDLE;
    if (qiv_vkCreateImage(device, &tmp_ci, nullptr, &tmp_img) != VK_SUCCESS ||
        tmp_img == VK_NULL_HANDLE) {
        pMemoryRequirements->memoryRequirements = {};
        return;
    }
    VkImageMemoryRequirementsInfo2 req_info{
        VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2,
        nullptr,
        tmp_img,
    };
    qiv_vkGetImageMemoryRequirements2(device, &req_info, pMemoryRequirements);
    qiv_vkDestroyImage(device, tmp_img, nullptr);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkGetImageSparseMemoryRequirements(
    VkDevice /*device*/,
    VkImage /*image*/,
    uint32_t* pSparseMemoryRequirementCount,
    VkSparseImageMemoryRequirements* /*pSparseMemoryRequirements*/) {
    if (pSparseMemoryRequirementCount != nullptr) {
        *pSparseMemoryRequirementCount = 0u;
    }
}

VKAPI_ATTR void VKAPI_CALL qiv_vkGetImageSparseMemoryRequirements2(
    VkDevice /*device*/,
    const VkImageSparseMemoryRequirementsInfo2* /*pInfo*/,
    uint32_t* pSparseMemoryRequirementCount,
    VkSparseImageMemoryRequirements2* /*pSparseMemoryRequirements*/) {
    if (pSparseMemoryRequirementCount != nullptr) {
        *pSparseMemoryRequirementCount = 0u;
    }
}

VKAPI_ATTR void VKAPI_CALL qiv_vkGetDeviceImageSparseMemoryRequirements(
    VkDevice /*device*/,
    const VkDeviceImageMemoryRequirements* /*pInfo*/,
    uint32_t* pSparseMemoryRequirementCount,
    VkSparseImageMemoryRequirements2* /*pSparseMemoryRequirements*/) {
    if (pSparseMemoryRequirementCount != nullptr) {
        *pSparseMemoryRequirementCount = 0u;
    }
}

VKAPI_ATTR void VKAPI_CALL qiv_vkGetImageSubresourceLayout(
    VkDevice device,
    VkImage image,
    const VkImageSubresource* pSubresource,
    VkSubresourceLayout* pLayout) {
    if (pLayout == nullptr) {
        return;
    }
    std::memset(pLayout, 0, sizeof(*pLayout));
    auto* dev = reinterpret_cast<QivVkDeviceObj*>(device);
    if (dev == nullptr || image == VK_NULL_HANDLE || pSubresource == nullptr) {
        return;
    }
    TrackedImageInfo info{};
    {
        std::lock_guard lock(dev->state_mutex);
        const auto it = dev->images.find(to_wire_id(image));
        if (it != dev->images.end()) {
            info = it->second;
        }
    }
    const uint32_t mip_w = std::max(1u, info.extent.width >> pSubresource->mipLevel);
    const uint32_t mip_h = std::max(1u, info.extent.height >> pSubresource->mipLevel);
    const uint32_t mip_d = std::max(1u, info.extent.depth >> pSubresource->mipLevel);
    const uint64_t bpp = (info.format == static_cast<uint32_t>(VK_FORMAT_R16G16B16A16_SFLOAT) ||
                          info.format == static_cast<uint32_t>(VK_FORMAT_R32G32_SFLOAT))
                             ? 8ULL
                             : ((info.format == static_cast<uint32_t>(VK_FORMAT_R32G32B32A32_SFLOAT))
                                    ? 16ULL
                                    : 4ULL);
    pLayout->offset = 0ULL;
    pLayout->rowPitch = static_cast<uint64_t>(mip_w) * bpp;
    pLayout->depthPitch = pLayout->rowPitch * static_cast<uint64_t>(mip_h);
    pLayout->arrayPitch = pLayout->depthPitch * static_cast<uint64_t>(mip_d);
    pLayout->size = pLayout->arrayPitch;
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkBindImageMemory2(
    VkDevice device,
    uint32_t bindInfoCount,
    const VkBindImageMemoryInfo* pBindInfos) {
    auto* dev = reinterpret_cast<QivVkDeviceObj*>(device);
    if (dev == nullptr || (bindInfoCount > 0u && pBindInfos == nullptr)) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (bindInfoCount == 0u) {
        return VK_SUCCESS;
    }
    std::vector<qiv::gfx::vk_wire::WireBindMemoryEntry> non_swapchain_entries;
    non_swapchain_entries.reserve(bindInfoCount);
    {
        std::lock_guard lock(dev->state_mutex);
        for (uint32_t i = 0u; i < bindInfoCount; ++i) {
            const uint64_t img_id = to_wire_id(pBindInfos[i].image);
            if (dev->swapchain_images.contains(img_id) ||
                find_pnext<VkNativeBufferANDROID>(
                    pBindInfos[i].pNext, VK_STRUCTURE_TYPE_NATIVE_BUFFER_ANDROID) != nullptr) {
                continue;
            }
            non_swapchain_entries.push_back({
                img_id,
                to_wire_id(pBindInfos[i].memory),
                pBindInfos[i].memoryOffset,
            });
        }
    }
    if (non_swapchain_entries.empty()) {
        return VK_SUCCESS;
    }

    const VkResult res = wire_status(
        dev,
        QIV_VK_OP_vkBindImageMemory2,
        [&non_swapchain_entries](qiv::gfx::VkWireWriter& w) {
            return w.write_array<qiv::gfx::vk_wire::WireBindMemoryEntry>(non_swapchain_entries);
        });
    if (res != VK_SUCCESS) {
        return res;
    }

    for (const auto& e : non_swapchain_entries) {
        TrackedImageInfo iinfo{};
        std::shared_ptr<ShadowMemoryEntry> mem;
        {
            std::lock_guard lock(dev->state_mutex);
            if (const auto iit = dev->images.find(e.resource_id); iit != dev->images.end()) {
                iit->second.bound_mem_id = e.memory_id;
                iit->second.bound_offset = e.memory_offset;
                iinfo = iit->second;
            }
            if (const auto mit = dev->memories.find(e.memory_id); mit != dev->memories.end()) {
                mem = mit->second;
            }
        }
        if (mem != nullptr && mem->mem_type_index == 1u &&
            is_gpu_writable_image_usage(iinfo.usage, iinfo.tiling) &&
            mem->alloc_size > e.memory_offset) {
            std::lock_guard mlock(mem->op_mutex);
            mem->gpu_writable_ranges.push_back(GpuWritableRange{
                .resource_id = e.resource_id,
                .offset = e.memory_offset,
                .size = mem->alloc_size - e.memory_offset,
                .gpu_dirty = false,
            });
        }
    }
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkBindImageMemory(
    VkDevice device,
    VkImage image,
    VkDeviceMemory memory,
    VkDeviceSize memoryOffset) {
    VkBindImageMemoryInfo info{
        VK_STRUCTURE_TYPE_BIND_IMAGE_MEMORY_INFO,
        nullptr,
        image,
        memory,
        memoryOffset,
    };
    return qiv_vkBindImageMemory2(device, 1u, &info);
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkCreateImageView(
    VkDevice device,
    const VkImageViewCreateInfo* pCreateInfo,
    const VkAllocationCallbacks* /*pAllocator*/,
    VkImageView* pView) {
    auto* dev = reinterpret_cast<QivVkDeviceObj*>(device);
    if (dev == nullptr || pCreateInfo == nullptr || pView == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    return wire_create_handle(
        dev,
        QIV_VK_OP_vkCreateImageView,
        [pCreateInfo](qiv::gfx::VkWireWriter& w) {
            return w.write_pod<uint32_t>(static_cast<uint32_t>(pCreateInfo->flags)) &&
                   w.write_pod<uint64_t>(to_wire_id(pCreateInfo->image)) &&
                   w.write_pod<uint32_t>(static_cast<uint32_t>(pCreateInfo->viewType)) &&
                   w.write_pod<uint32_t>(static_cast<uint32_t>(pCreateInfo->format)) &&
                   w.write_pod<uint32_t>(static_cast<uint32_t>(pCreateInfo->components.r)) &&
                   w.write_pod<uint32_t>(static_cast<uint32_t>(pCreateInfo->components.g)) &&
                   w.write_pod<uint32_t>(static_cast<uint32_t>(pCreateInfo->components.b)) &&
                   w.write_pod<uint32_t>(static_cast<uint32_t>(pCreateInfo->components.a)) &&
                   w.write_pod<uint32_t>(
                       static_cast<uint32_t>(pCreateInfo->subresourceRange.aspectMask)) &&
                   w.write_pod<uint32_t>(pCreateInfo->subresourceRange.baseMipLevel) &&
                   w.write_pod<uint32_t>(pCreateInfo->subresourceRange.levelCount) &&
                   w.write_pod<uint32_t>(pCreateInfo->subresourceRange.baseArrayLayer) &&
                   w.write_pod<uint32_t>(pCreateInfo->subresourceRange.layerCount);
        },
        [pView](uint64_t id) { *pView = from_wire_id<VkImageView>(id); });
}

VKAPI_ATTR void VKAPI_CALL qiv_vkDestroyImageView(
    VkDevice device,
    VkImageView imageView,
    const VkAllocationCallbacks* /*pAllocator*/) {
    wire_destroy_id(
        reinterpret_cast<QivVkDeviceObj*>(device), QIV_VK_OP_vkDestroyImageView, imageView);
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkCreateSampler(
    VkDevice device,
    const VkSamplerCreateInfo* pCreateInfo,
    const VkAllocationCallbacks* /*pAllocator*/,
    VkSampler* pSampler) {
    auto* dev = reinterpret_cast<QivVkDeviceObj*>(device);
    if (dev == nullptr || pCreateInfo == nullptr || pSampler == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    return wire_create_handle(
        dev,
        QIV_VK_OP_vkCreateSampler,
        [pCreateInfo](qiv::gfx::VkWireWriter& w) {
            return w.write_pod<uint32_t>(static_cast<uint32_t>(pCreateInfo->flags)) &&
                   w.write_pod<uint32_t>(static_cast<uint32_t>(pCreateInfo->magFilter)) &&
                   w.write_pod<uint32_t>(static_cast<uint32_t>(pCreateInfo->minFilter)) &&
                   w.write_pod<uint32_t>(static_cast<uint32_t>(pCreateInfo->mipmapMode)) &&
                   w.write_pod<uint32_t>(static_cast<uint32_t>(pCreateInfo->addressModeU)) &&
                   w.write_pod<uint32_t>(static_cast<uint32_t>(pCreateInfo->addressModeV)) &&
                   w.write_pod<uint32_t>(static_cast<uint32_t>(pCreateInfo->addressModeW)) &&
                   w.write_pod<float>(pCreateInfo->mipLodBias) &&
                   w.write_pod<uint32_t>(pCreateInfo->anisotropyEnable != VK_FALSE ? 1u : 0u) &&
                   w.write_pod<float>(pCreateInfo->maxAnisotropy) &&
                   w.write_pod<uint32_t>(pCreateInfo->compareEnable != VK_FALSE ? 1u : 0u) &&
                   w.write_pod<uint32_t>(static_cast<uint32_t>(pCreateInfo->compareOp)) &&
                   w.write_pod<float>(pCreateInfo->minLod) &&
                   w.write_pod<float>(pCreateInfo->maxLod) &&
                   w.write_pod<uint32_t>(static_cast<uint32_t>(pCreateInfo->borderColor)) &&
                   w.write_pod<uint32_t>(
                       pCreateInfo->unnormalizedCoordinates != VK_FALSE ? 1u : 0u);
        },
        [pSampler](uint64_t id) { *pSampler = from_wire_id<VkSampler>(id); });
}

VKAPI_ATTR void VKAPI_CALL qiv_vkDestroySampler(
    VkDevice device,
    VkSampler sampler,
    const VkAllocationCallbacks* /*pAllocator*/) {
    wire_destroy_id(reinterpret_cast<QivVkDeviceObj*>(device), QIV_VK_OP_vkDestroySampler, sampler);
}

// =========================================================================
// Shaders, PipelineCaches, Descriptors, RenderPasses, Framebuffers, Pipelines
// =========================================================================

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkCreateShaderModule(
    VkDevice device,
    const VkShaderModuleCreateInfo* pCreateInfo,
    const VkAllocationCallbacks* /*pAllocator*/,
    VkShaderModule* pShaderModule) {
    auto* dev = reinterpret_cast<QivVkDeviceObj*>(device);
    if (dev == nullptr || pCreateInfo == nullptr || pShaderModule == nullptr ||
        pCreateInfo->pCode == nullptr || pCreateInfo->codeSize == 0u) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    return wire_create_handle(
        dev,
        QIV_VK_OP_vkCreateShaderModule,
        [pCreateInfo](qiv::gfx::VkWireWriter& w) {
            return w.write_pod<uint32_t>(static_cast<uint32_t>(pCreateInfo->flags)) &&
                   w.write_bytes(pCreateInfo->pCode, pCreateInfo->codeSize);
        },
        [pShaderModule](uint64_t id) { *pShaderModule = from_wire_id<VkShaderModule>(id); });
}

VKAPI_ATTR void VKAPI_CALL qiv_vkDestroyShaderModule(
    VkDevice device,
    VkShaderModule shaderModule,
    const VkAllocationCallbacks* /*pAllocator*/) {
    wire_destroy_id(
        reinterpret_cast<QivVkDeviceObj*>(device), QIV_VK_OP_vkDestroyShaderModule, shaderModule);
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkCreatePipelineCache(
    VkDevice device,
    const VkPipelineCacheCreateInfo* pCreateInfo,
    const VkAllocationCallbacks* /*pAllocator*/,
    VkPipelineCache* pPipelineCache) {
    auto* dev = reinterpret_cast<QivVkDeviceObj*>(device);
    if (dev == nullptr || pCreateInfo == nullptr || pPipelineCache == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    const uint64_t id =
        0xCACA000000000000ULL | dev->next_pcache_id.fetch_add(1ULL, std::memory_order_relaxed);
    {
        std::lock_guard lock(dev->state_mutex);
        dev->pipeline_caches.insert(id);
    }
    *pPipelineCache = from_wire_id<VkPipelineCache>(id);
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL qiv_vkDestroyPipelineCache(
    VkDevice device,
    VkPipelineCache pipelineCache,
    const VkAllocationCallbacks* /*pAllocator*/) {
    auto* dev = reinterpret_cast<QivVkDeviceObj*>(device);
    if (dev != nullptr && pipelineCache != VK_NULL_HANDLE) {
        std::lock_guard lock(dev->state_mutex);
        dev->pipeline_caches.erase(to_wire_id(pipelineCache));
    }
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkGetPipelineCacheData(
    VkDevice device,
    VkPipelineCache /*pipelineCache*/,
    size_t* pDataSize,
    void* pData) {
    auto* dev = reinterpret_cast<QivVkDeviceObj*>(device);
    if (dev == nullptr || pDataSize == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    constexpr size_t kHdrBytes = 32u;
    if (pData == nullptr) {
        *pDataSize = kHdrBytes;
        return VK_SUCCESS;
    }
    if (*pDataSize < kHdrBytes) {
        *pDataSize = 0u;
        return VK_INCOMPLETE;
    }
    VkPhysicalDeviceProperties props{};
    qiv_vkGetPhysicalDeviceProperties(reinterpret_cast<VkPhysicalDevice>(dev->phys), &props);
    VkPipelineCacheHeaderVersionOne hdr{};
    hdr.headerSize = 32u;
    hdr.headerVersion = VK_PIPELINE_CACHE_HEADER_VERSION_ONE;
    hdr.vendorID = props.vendorID;
    hdr.deviceID = props.deviceID;
    std::memcpy(hdr.pipelineCacheUUID, props.pipelineCacheUUID, VK_UUID_SIZE);
    std::memcpy(pData, &hdr, sizeof(hdr));
    *pDataSize = kHdrBytes;
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkMergePipelineCaches(
    VkDevice /*device*/,
    VkPipelineCache /*dstCache*/,
    uint32_t /*srcCacheCount*/,
    const VkPipelineCache* /*pSrcCaches*/) {
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkCreateDescriptorSetLayout(
    VkDevice device,
    const VkDescriptorSetLayoutCreateInfo* pCreateInfo,
    const VkAllocationCallbacks* /*pAllocator*/,
    VkDescriptorSetLayout* pSetLayout) {
    auto* dev = reinterpret_cast<QivVkDeviceObj*>(device);
    if (dev == nullptr || pCreateInfo == nullptr || pSetLayout == nullptr ||
        (pCreateInfo->bindingCount > 0u && pCreateInfo->pBindings == nullptr)) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    std::unordered_set<uint32_t> imm_bindings;
    uint64_t id = 0ULL;
    const VkResult res = wire_create_handle(
        dev,
        QIV_VK_OP_vkCreateDescriptorSetLayout,
        [&](qiv::gfx::VkWireWriter& w) {
            if (!w.write_pod<uint32_t>(static_cast<uint32_t>(pCreateInfo->flags)) ||
                !w.write_pod<uint32_t>(pCreateInfo->bindingCount)) {
                return false;
            }
            for (uint32_t i = 0u; i < pCreateInfo->bindingCount; ++i) {
                const auto& b = pCreateInfo->pBindings[i];
                const bool has_imm =
                    (b.descriptorCount > 0u && b.pImmutableSamplers != nullptr &&
                     (b.descriptorType == VK_DESCRIPTOR_TYPE_SAMPLER ||
                      b.descriptorType == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER));
                if (has_imm) {
                    imm_bindings.insert(b.binding);
                }
                const uint32_t imm_cnt = has_imm ? b.descriptorCount : 0u;
                if (!w.write_pod<uint32_t>(b.binding) ||
                    !w.write_pod<uint32_t>(static_cast<uint32_t>(b.descriptorType)) ||
                    !w.write_pod<uint32_t>(b.descriptorCount) ||
                    !w.write_pod<uint32_t>(static_cast<uint32_t>(b.stageFlags)) ||
                    !w.write_pod<uint32_t>(imm_cnt)) {
                    return false;
                }
                for (uint32_t s = 0u; s < imm_cnt; ++s) {
                    if (!w.write_pod<uint64_t>(to_wire_id(b.pImmutableSamplers[s]))) {
                        return false;
                    }
                }
            }
            return true;
        },
        [&id](uint64_t out_id) { id = out_id; });
    if (res != VK_SUCCESS) {
        return res;
    }
    if (!imm_bindings.empty()) {
        std::lock_guard lock(dev->state_mutex);
        dev->dsl_immutable_samplers[id] = std::move(imm_bindings);
    }
    *pSetLayout = from_wire_id<VkDescriptorSetLayout>(id);
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL qiv_vkDestroyDescriptorSetLayout(
    VkDevice device,
    VkDescriptorSetLayout descriptorSetLayout,
    const VkAllocationCallbacks* /*pAllocator*/) {
    auto* dev = reinterpret_cast<QivVkDeviceObj*>(device);
    if (dev != nullptr && descriptorSetLayout != VK_NULL_HANDLE) {
        std::lock_guard lock(dev->state_mutex);
        dev->dsl_immutable_samplers.erase(to_wire_id(descriptorSetLayout));
    }
    wire_destroy_id(dev, QIV_VK_OP_vkDestroyDescriptorSetLayout, descriptorSetLayout);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkGetDescriptorSetLayoutSupport(
    VkDevice /*device*/,
    const VkDescriptorSetLayoutCreateInfo* pCreateInfo,
    VkDescriptorSetLayoutSupport* pSupport) {
    if (pSupport == nullptr || pCreateInfo == nullptr) {
        return;
    }
    pSupport->supported = VK_TRUE;
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkCreatePipelineLayout(
    VkDevice device,
    const VkPipelineLayoutCreateInfo* pCreateInfo,
    const VkAllocationCallbacks* /*pAllocator*/,
    VkPipelineLayout* pPipelineLayout) {
    auto* dev = reinterpret_cast<QivVkDeviceObj*>(device);
    if (dev == nullptr || pCreateInfo == nullptr || pPipelineLayout == nullptr ||
        (pCreateInfo->setLayoutCount > 0u && pCreateInfo->pSetLayouts == nullptr) ||
        (pCreateInfo->pushConstantRangeCount > 0u && pCreateInfo->pPushConstantRanges == nullptr)) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    std::vector<uint64_t> set_layouts;
    set_layouts.reserve(pCreateInfo->setLayoutCount);
    for (uint32_t i = 0u; i < pCreateInfo->setLayoutCount; ++i) {
        set_layouts.push_back(to_wire_id(pCreateInfo->pSetLayouts[i]));
    }
    std::vector<qiv::gfx::vk_wire::WirePushConstantRange> ranges;
    ranges.reserve(pCreateInfo->pushConstantRangeCount);
    for (uint32_t i = 0u; i < pCreateInfo->pushConstantRangeCount; ++i) {
        const auto& pc = pCreateInfo->pPushConstantRanges[i];
        ranges.push_back({static_cast<uint32_t>(pc.stageFlags), pc.offset, pc.size});
    }
    return wire_create_handle(
        dev,
        QIV_VK_OP_vkCreatePipelineLayout,
        [&](qiv::gfx::VkWireWriter& w) {
            return w.write_pod<uint32_t>(static_cast<uint32_t>(pCreateInfo->flags)) &&
                   w.write_array<uint64_t>(set_layouts) &&
                   w.write_array<qiv::gfx::vk_wire::WirePushConstantRange>(ranges);
        },
        [pPipelineLayout](uint64_t id) { *pPipelineLayout = from_wire_id<VkPipelineLayout>(id); });
}

VKAPI_ATTR void VKAPI_CALL qiv_vkDestroyPipelineLayout(
    VkDevice device,
    VkPipelineLayout pipelineLayout,
    const VkAllocationCallbacks* /*pAllocator*/) {
    wire_destroy_id(
        reinterpret_cast<QivVkDeviceObj*>(device),
        QIV_VK_OP_vkDestroyPipelineLayout,
        pipelineLayout);
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkCreateDescriptorPool(
    VkDevice device,
    const VkDescriptorPoolCreateInfo* pCreateInfo,
    const VkAllocationCallbacks* /*pAllocator*/,
    VkDescriptorPool* pDescriptorPool) {
    auto* dev = reinterpret_cast<QivVkDeviceObj*>(device);
    if (dev == nullptr || pCreateInfo == nullptr || pDescriptorPool == nullptr ||
        (pCreateInfo->poolSizeCount > 0u && pCreateInfo->pPoolSizes == nullptr)) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    uint32_t max_iub = 0u;
    if (const auto* iub = find_pnext<VkDescriptorPoolInlineUniformBlockCreateInfo>(
            pCreateInfo->pNext,
            VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_INLINE_UNIFORM_BLOCK_CREATE_INFO);
        iub != nullptr) {
        max_iub = iub->maxInlineUniformBlockBindings;
    }
    std::vector<qiv::gfx::vk_wire::WireDescriptorPoolSize> sizes;
    sizes.reserve(pCreateInfo->poolSizeCount);
    for (uint32_t i = 0u; i < pCreateInfo->poolSizeCount; ++i) {
        sizes.push_back({
            static_cast<uint32_t>(pCreateInfo->pPoolSizes[i].type),
            pCreateInfo->pPoolSizes[i].descriptorCount,
        });
    }
    return wire_create_handle(
        dev,
        QIV_VK_OP_vkCreateDescriptorPool,
        [&](qiv::gfx::VkWireWriter& w) {
            return w.write_pod<uint32_t>(static_cast<uint32_t>(pCreateInfo->flags)) &&
                   w.write_pod<uint32_t>(pCreateInfo->maxSets) &&
                   w.write_pod<uint32_t>(max_iub) &&
                   w.write_array<qiv::gfx::vk_wire::WireDescriptorPoolSize>(sizes);
        },
        [pDescriptorPool](uint64_t id) { *pDescriptorPool = from_wire_id<VkDescriptorPool>(id); });
}

void clear_descriptor_pool_tracking(QivVkDeviceObj* dev, VkDescriptorPool descriptorPool) {
    if (dev == nullptr || descriptorPool == VK_NULL_HANDLE) {
        return;
    }
    const uint64_t pool_id = to_wire_id(descriptorPool);
    std::lock_guard lock(dev->state_mutex);
    if (const auto pit = dev->descriptor_pool_to_sets.find(pool_id);
        pit != dev->descriptor_pool_to_sets.end()) {
        for (uint64_t set_id : pit->second) {
            dev->descriptor_set_to_dsl.erase(set_id);
        }
        dev->descriptor_pool_to_sets.erase(pit);
    }
}

VKAPI_ATTR void VKAPI_CALL qiv_vkDestroyDescriptorPool(
    VkDevice device,
    VkDescriptorPool descriptorPool,
    const VkAllocationCallbacks* /*pAllocator*/) {
    auto* dev = reinterpret_cast<QivVkDeviceObj*>(device);
    clear_descriptor_pool_tracking(dev, descriptorPool);
    wire_destroy_id(dev, QIV_VK_OP_vkDestroyDescriptorPool, descriptorPool);
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkResetDescriptorPool(
    VkDevice device,
    VkDescriptorPool descriptorPool,
    VkDescriptorPoolResetFlags flags) {
    auto* dev = reinterpret_cast<QivVkDeviceObj*>(device);
    const VkResult res = wire_status(
        dev,
        QIV_VK_OP_vkResetDescriptorPool,
        [descriptorPool, flags](qiv::gfx::VkWireWriter& w) {
            return w.write_pod<uint64_t>(to_wire_id(descriptorPool)) &&
                   w.write_pod<uint32_t>(static_cast<uint32_t>(flags));
        });
    if (res == VK_SUCCESS) {
        clear_descriptor_pool_tracking(dev, descriptorPool);
    }
    return res;
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkAllocateDescriptorSets(
    VkDevice device,
    const VkDescriptorSetAllocateInfo* pAllocateInfo,
    VkDescriptorSet* pDescriptorSets) {
    auto* dev = reinterpret_cast<QivVkDeviceObj*>(device);
    if (dev == nullptr || pAllocateInfo == nullptr || pDescriptorSets == nullptr ||
        pAllocateInfo->descriptorSetCount == 0u || pAllocateInfo->pSetLayouts == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    std::vector<uint64_t> dsl_ids;
    dsl_ids.reserve(pAllocateInfo->descriptorSetCount);
    for (uint32_t i = 0u; i < pAllocateInfo->descriptorSetCount; ++i) {
        dsl_ids.push_back(to_wire_id(pAllocateInfo->pSetLayouts[i]));
    }
    std::vector<uint64_t> out_ids;
    const uint64_t pool_id = to_wire_id(pAllocateInfo->descriptorPool);
    const VkResult res = wire_transact(
        dev,
        QIV_VK_OP_vkAllocateDescriptorSets,
        [&](qiv::gfx::VkWireWriter& w) {
            return w.write_pod<uint64_t>(pool_id) &&
                   w.write_array<uint64_t>(dsl_ids);
        },
        [&](VkResult vres, qiv::gfx::VkWireReader& rr) {
            if (vres != VK_SUCCESS) {
                return true;
            }
            return rr.read_array<uint64_t>(out_ids, dsl_ids.size()) && rr.at_end() &&
                   out_ids.size() == dsl_ids.size();
        });
    if (res != VK_SUCCESS) {
        return res;
    }
    {
        std::lock_guard lock(dev->state_mutex);
        auto& pool_sets = dev->descriptor_pool_to_sets[pool_id];
        for (size_t i = 0u; i < out_ids.size(); ++i) {
            dev->descriptor_set_to_dsl[out_ids[i]] = dsl_ids[i];
            pool_sets.insert(out_ids[i]);
            pDescriptorSets[i] = from_wire_id<VkDescriptorSet>(out_ids[i]);
        }
    }
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkFreeDescriptorSets(
    VkDevice device,
    VkDescriptorPool descriptorPool,
    uint32_t descriptorSetCount,
    const VkDescriptorSet* pDescriptorSets) {
    auto* dev = reinterpret_cast<QivVkDeviceObj*>(device);
    if (dev == nullptr || (descriptorSetCount > 0u && pDescriptorSets == nullptr)) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    std::vector<uint64_t> ids;
    ids.reserve(descriptorSetCount);
    for (uint32_t i = 0u; i < descriptorSetCount; ++i) {
        ids.push_back(to_wire_id(pDescriptorSets[i]));
    }
    const uint64_t pool_id = to_wire_id(descriptorPool);
    const VkResult res = wire_status(
        dev,
        QIV_VK_OP_vkFreeDescriptorSets,
        [pool_id, &ids](qiv::gfx::VkWireWriter& w) {
            return w.write_pod<uint64_t>(pool_id) &&
                   w.write_array<uint64_t>(ids);
        });
    if (res == VK_SUCCESS) {
        std::lock_guard lock(dev->state_mutex);
        const auto pit = dev->descriptor_pool_to_sets.find(pool_id);
        for (uint64_t id : ids) {
            dev->descriptor_set_to_dsl.erase(id);
            if (pit != dev->descriptor_pool_to_sets.end()) {
                pit->second.erase(id);
            }
        }
    }
    return res;
}

VKAPI_ATTR void VKAPI_CALL qiv_vkUpdateDescriptorSets(
    VkDevice device,
    uint32_t descriptorWriteCount,
    const VkWriteDescriptorSet* pDescriptorWrites,
    uint32_t descriptorCopyCount,
    const VkCopyDescriptorSet* pDescriptorCopies) {
    auto* dev = reinterpret_cast<QivVkDeviceObj*>(device);
    if (dev == nullptr ||
        (descriptorWriteCount > 0u && pDescriptorWrites == nullptr) ||
        (descriptorCopyCount > 0u && pDescriptorCopies == nullptr)) {
        return;
    }

    auto has_immutable_sampler = [dev](uint64_t set_id, uint32_t binding) -> bool {
        std::lock_guard lock(dev->state_mutex);
        const auto sit = dev->descriptor_set_to_dsl.find(set_id);
        if (sit == dev->descriptor_set_to_dsl.end()) {
            return false;
        }
        const auto dit = dev->dsl_immutable_samplers.find(sit->second);
        return (dit != dev->dsl_immutable_samplers.end()) && dit->second.contains(binding);
    };

    std::vector<uint32_t> active_writes;
    active_writes.reserve(descriptorWriteCount);
    for (uint32_t i = 0u; i < descriptorWriteCount; ++i) {
        if (pDescriptorWrites[i].descriptorCount > 0u) {
            active_writes.push_back(i);
        }
    }
    if (active_writes.empty() && descriptorCopyCount == 0u) {
        return;
    }

    (void)wire_status(
        dev,
        QIV_VK_OP_vkUpdateDescriptorSets,
        [&](qiv::gfx::VkWireWriter& w) {
            if (!w.write_pod<uint32_t>(static_cast<uint32_t>(active_writes.size()))) {
                return false;
            }
            for (uint32_t idx : active_writes) {
                const VkWriteDescriptorSet& wr = pDescriptorWrites[idx];
                const uint32_t kind = descriptor_payload_kind(wr.descriptorType);
                if (kind == UINT32_MAX) {
                    return false;
                }
                const uint64_t dst_set_id = to_wire_id(wr.dstSet);
                if (!w.write_pod<uint64_t>(dst_set_id) ||
                    !w.write_pod<uint32_t>(wr.dstBinding) ||
                    !w.write_pod<uint32_t>(wr.dstArrayElement) ||
                    !w.write_pod<uint32_t>(wr.descriptorCount) ||
                    !w.write_pod<uint32_t>(static_cast<uint32_t>(wr.descriptorType)) ||
                    !w.write_pod<uint32_t>(kind)) {
                    return false;
                }
                if (kind == 0u) {
                    if (wr.pImageInfo == nullptr) {
                        return false;
                    }
                    const bool imm = has_immutable_sampler(dst_set_id, wr.dstBinding);
                    for (uint32_t k = 0u; k < wr.descriptorCount; ++k) {
                        const auto wi = sanitize_descriptor_image_info(
                            wr.pImageInfo[k], static_cast<uint32_t>(wr.descriptorType), imm);
                        if (!w.write_pod(wi)) {
                            return false;
                        }
                    }
                } else if (kind == 1u) {
                    if (wr.pBufferInfo == nullptr) {
                        return false;
                    }
                    for (uint32_t k = 0u; k < wr.descriptorCount; ++k) {
                        const qiv::gfx::vk_wire::WireDescriptorBufferInfo wb{
                            to_wire_id(wr.pBufferInfo[k].buffer),
                            wr.pBufferInfo[k].offset,
                            wr.pBufferInfo[k].range,
                        };
                        if (!w.write_pod(wb)) {
                            return false;
                        }
                    }
                } else if (kind == 2u) {
                    if (wr.pTexelBufferView == nullptr) {
                        return false;
                    }
                    for (uint32_t k = 0u; k < wr.descriptorCount; ++k) {
                        if (!w.write_pod<uint64_t>(to_wire_id(wr.pTexelBufferView[k]))) {
                            return false;
                        }
                    }
                } else if (kind == 3u) {
                    const auto* iub = find_pnext<VkWriteDescriptorSetInlineUniformBlock>(
                        wr.pNext, VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_INLINE_UNIFORM_BLOCK);
                    if (iub == nullptr || iub->dataSize != wr.descriptorCount ||
                        iub->pData == nullptr) {
                        return false;
                    }
                    if (!w.write_bytes(iub->pData, iub->dataSize)) {
                        return false;
                    }
                }
            }
            if (!w.write_pod<uint32_t>(descriptorCopyCount)) {
                return false;
            }
            for (uint32_t c = 0u; c < descriptorCopyCount; ++c) {
                const VkCopyDescriptorSet& cp = pDescriptorCopies[c];
                if (!w.write_pod<uint64_t>(to_wire_id(cp.srcSet)) ||
                    !w.write_pod<uint32_t>(cp.srcBinding) ||
                    !w.write_pod<uint32_t>(cp.srcArrayElement) ||
                    !w.write_pod<uint64_t>(to_wire_id(cp.dstSet)) ||
                    !w.write_pod<uint32_t>(cp.dstBinding) ||
                    !w.write_pod<uint32_t>(cp.dstArrayElement) ||
                    !w.write_pod<uint32_t>(cp.descriptorCount)) {
                    return false;
                }
            }
            return true;
        });
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkCreateDescriptorUpdateTemplate(
    VkDevice device,
    const VkDescriptorUpdateTemplateCreateInfo* pCreateInfo,
    const VkAllocationCallbacks* /*pAllocator*/,
    VkDescriptorUpdateTemplate* pDescriptorUpdateTemplate) {
    auto* dev = reinterpret_cast<QivVkDeviceObj*>(device);
    if (dev == nullptr || pCreateInfo == nullptr || pDescriptorUpdateTemplate == nullptr ||
        pCreateInfo->descriptorUpdateEntryCount == 0u ||
        pCreateInfo->pDescriptorUpdateEntries == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    std::vector<qiv::gfx::vk_wire::WireDescriptorUpdateTemplateEntry> entries;
    entries.reserve(pCreateInfo->descriptorUpdateEntryCount);
    for (uint32_t i = 0u; i < pCreateInfo->descriptorUpdateEntryCount; ++i) {
        const auto& e = pCreateInfo->pDescriptorUpdateEntries[i];
        entries.push_back({
            e.dstBinding,
            e.dstArrayElement,
            e.descriptorCount,
            static_cast<uint32_t>(e.descriptorType),
            static_cast<uint32_t>(e.offset),
            static_cast<uint32_t>(e.stride),
        });
    }
    uint64_t id = 0ULL;
    const VkResult res = wire_create_handle(
        dev,
        QIV_VK_OP_vkCreateDescriptorUpdateTemplate,
        [&](qiv::gfx::VkWireWriter& w) {
            return w.write_pod<uint32_t>(static_cast<uint32_t>(pCreateInfo->flags)) &&
                   w.write_pod<uint32_t>(static_cast<uint32_t>(pCreateInfo->templateType)) &&
                   w.write_pod<uint64_t>(to_wire_id(pCreateInfo->descriptorSetLayout)) &&
                   w.write_pod<uint32_t>(static_cast<uint32_t>(pCreateInfo->pipelineBindPoint)) &&
                   w.write_pod<uint64_t>(to_wire_id(pCreateInfo->pipelineLayout)) &&
                   w.write_pod<uint32_t>(pCreateInfo->set) &&
                   w.write_array<qiv::gfx::vk_wire::WireDescriptorUpdateTemplateEntry>(entries);
        },
        [&id](uint64_t out_id) { id = out_id; });
    if (res != VK_SUCCESS) {
        return res;
    }
    {
        std::lock_guard lock(dev->state_mutex);
        dev->descriptor_templates[id] = std::move(entries);
    }
    *pDescriptorUpdateTemplate = from_wire_id<VkDescriptorUpdateTemplate>(id);
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL qiv_vkDestroyDescriptorUpdateTemplate(
    VkDevice device,
    VkDescriptorUpdateTemplate descriptorUpdateTemplate,
    const VkAllocationCallbacks* /*pAllocator*/) {
    auto* dev = reinterpret_cast<QivVkDeviceObj*>(device);
    if (dev != nullptr && descriptorUpdateTemplate != VK_NULL_HANDLE) {
        std::lock_guard lock(dev->state_mutex);
        dev->descriptor_templates.erase(to_wire_id(descriptorUpdateTemplate));
    }
    wire_destroy_id(
        dev, QIV_VK_OP_vkDestroyDescriptorUpdateTemplate, descriptorUpdateTemplate);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkUpdateDescriptorSetWithTemplate(
    VkDevice device,
    VkDescriptorSet descriptorSet,
    VkDescriptorUpdateTemplate descriptorUpdateTemplate,
    const void* pData) {
    auto* dev = reinterpret_cast<QivVkDeviceObj*>(device);
    if (dev == nullptr || pData == nullptr || descriptorSet == VK_NULL_HANDLE ||
        descriptorUpdateTemplate == VK_NULL_HANDLE) {
        return;
    }
    const uint64_t set_id = to_wire_id(descriptorSet);
    const uint64_t tmpl_id = to_wire_id(descriptorUpdateTemplate);
    std::vector<qiv::gfx::vk_wire::WireDescriptorUpdateTemplateEntry> slots;
    std::unordered_set<uint32_t> imm_bindings;
    {
        std::lock_guard lock(dev->state_mutex);
        const auto tit = dev->descriptor_templates.find(tmpl_id);
        if (tit == dev->descriptor_templates.end()) {
            return;
        }
        slots = tit->second;
        if (const auto sit = dev->descriptor_set_to_dsl.find(set_id);
            sit != dev->descriptor_set_to_dsl.end()) {
            if (const auto dit = dev->dsl_immutable_samplers.find(sit->second);
                dit != dev->dsl_immutable_samplers.end()) {
                imm_bindings = dit->second;
            }
        }
    }

    const auto* raw = static_cast<const uint8_t*>(pData);
    (void)wire_status(
        dev,
        QIV_VK_OP_vkUpdateDescriptorSetWithTemplate,
        [&](qiv::gfx::VkWireWriter& w) {
            if (!w.write_pod<uint64_t>(set_id) || !w.write_pod<uint64_t>(tmpl_id)) {
                return false;
            }
            for (const auto& slot : slots) {
                const uint32_t kind =
                    descriptor_payload_kind(static_cast<VkDescriptorType>(slot.descriptor_type));
                if (kind == UINT32_MAX) {
                    return false;
                }
                if (kind == 3u) {
                    if (!w.write_bytes(raw + slot.offset, slot.descriptor_count)) {
                        return false;
                    }
                    continue;
                }
                const bool imm = imm_bindings.contains(slot.dst_binding);
                for (uint32_t i = 0u; i < slot.descriptor_count; ++i) {
                    const uint8_t* ptr =
                        raw + slot.offset + static_cast<size_t>(i) * static_cast<size_t>(slot.stride);
                    if (kind == 0u) {
                        VkDescriptorImageInfo img{};
                        std::memcpy(&img, ptr, sizeof(img));
                        if (!w.write_pod(sanitize_descriptor_image_info(
                                img, slot.descriptor_type, imm))) {
                            return false;
                        }
                    } else if (kind == 1u) {
                        VkDescriptorBufferInfo buf{};
                        std::memcpy(&buf, ptr, sizeof(buf));
                        const qiv::gfx::vk_wire::WireDescriptorBufferInfo wb{
                            to_wire_id(buf.buffer),
                            buf.offset,
                            buf.range,
                        };
                        if (!w.write_pod(wb)) {
                            return false;
                        }
                    } else if (kind == 2u) {
                        VkBufferView bv = VK_NULL_HANDLE;
                        std::memcpy(&bv, ptr, sizeof(bv));
                        if (!w.write_pod<uint64_t>(to_wire_id(bv))) {
                            return false;
                        }
                    }
                }
            }
            return true;
        });
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkCreateRenderPass(
    VkDevice device,
    const VkRenderPassCreateInfo* pCreateInfo,
    const VkAllocationCallbacks* /*pAllocator*/,
    VkRenderPass* pRenderPass) {
    auto* dev = reinterpret_cast<QivVkDeviceObj*>(device);
    if (dev == nullptr || pCreateInfo == nullptr || pRenderPass == nullptr ||
        pCreateInfo->subpassCount == 0u || pCreateInfo->pSubpasses == nullptr ||
        (pCreateInfo->attachmentCount > 0u && pCreateInfo->pAttachments == nullptr) ||
        (pCreateInfo->dependencyCount > 0u && pCreateInfo->pDependencies == nullptr)) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    return wire_create_handle(
        dev,
        QIV_VK_OP_vkCreateRenderPass,
        [pCreateInfo](qiv::gfx::VkWireWriter& w) {
            std::vector<qiv::gfx::vk_wire::WireAttachmentDescription> atts;
            atts.reserve(pCreateInfo->attachmentCount);
            for (uint32_t i = 0u; i < pCreateInfo->attachmentCount; ++i) {
                const auto& a = pCreateInfo->pAttachments[i];
                atts.push_back({
                    static_cast<uint32_t>(a.flags),
                    static_cast<uint32_t>(a.format),
                    static_cast<uint32_t>(a.samples),
                    static_cast<uint32_t>(a.loadOp),
                    static_cast<uint32_t>(a.storeOp),
                    static_cast<uint32_t>(a.stencilLoadOp),
                    static_cast<uint32_t>(a.stencilStoreOp),
                    static_cast<uint32_t>(a.initialLayout),
                    static_cast<uint32_t>(a.finalLayout),
                });
            }
            if (!w.write_pod<uint32_t>(static_cast<uint32_t>(pCreateInfo->flags)) ||
                !w.write_array<qiv::gfx::vk_wire::WireAttachmentDescription>(atts) ||
                !w.write_pod<uint32_t>(pCreateInfo->subpassCount)) {
                return false;
            }
            auto pack_refs = [](uint32_t n, const VkAttachmentReference* src) {
                std::vector<qiv::gfx::vk_wire::WireAttachmentRef> dst;
                dst.reserve(n);
                for (uint32_t i = 0u; i < n && src != nullptr; ++i) {
                    dst.push_back({src[i].attachment, static_cast<uint32_t>(src[i].layout)});
                }
                return dst;
            };
            for (uint32_t i = 0u; i < pCreateInfo->subpassCount; ++i) {
                const auto& sp = pCreateInfo->pSubpasses[i];
                if ((sp.inputAttachmentCount > 0u && sp.pInputAttachments == nullptr) ||
                    (sp.colorAttachmentCount > 0u && sp.pColorAttachments == nullptr) ||
                    (sp.preserveAttachmentCount > 0u && sp.pPreserveAttachments == nullptr)) {
                    return false;
                }
                const auto inputs = pack_refs(sp.inputAttachmentCount, sp.pInputAttachments);
                const auto colors = pack_refs(sp.colorAttachmentCount, sp.pColorAttachments);
                const auto resolves = pack_refs(
                    (sp.pResolveAttachments != nullptr) ? sp.colorAttachmentCount : 0u,
                    sp.pResolveAttachments);
                const uint32_t has_ds = (sp.pDepthStencilAttachment != nullptr) ? 1u : 0u;
                const qiv::gfx::vk_wire::WireAttachmentRef w_ds =
                    (has_ds != 0u)
                        ? qiv::gfx::vk_wire::WireAttachmentRef{
                              sp.pDepthStencilAttachment->attachment,
                              static_cast<uint32_t>(sp.pDepthStencilAttachment->layout)}
                        : qiv::gfx::vk_wire::WireAttachmentRef{};
                if (!w.write_pod<uint32_t>(static_cast<uint32_t>(sp.flags)) ||
                    !w.write_pod<uint32_t>(static_cast<uint32_t>(sp.pipelineBindPoint)) ||
                    !w.write_array<qiv::gfx::vk_wire::WireAttachmentRef>(inputs) ||
                    !w.write_array<qiv::gfx::vk_wire::WireAttachmentRef>(colors) ||
                    !w.write_array<qiv::gfx::vk_wire::WireAttachmentRef>(resolves) ||
                    !w.write_pod<uint32_t>(has_ds) ||
                    !w.write_pod(w_ds) ||
                    !w.write_array<uint32_t>(sp.pPreserveAttachments, sp.preserveAttachmentCount)) {
                    return false;
                }
            }
            std::vector<qiv::gfx::vk_wire::WireSubpassDependency> deps;
            deps.reserve(pCreateInfo->dependencyCount);
            for (uint32_t i = 0u; i < pCreateInfo->dependencyCount; ++i) {
                const auto& d = pCreateInfo->pDependencies[i];
                deps.push_back({
                    d.srcSubpass,
                    d.dstSubpass,
                    static_cast<uint32_t>(d.srcStageMask),
                    static_cast<uint32_t>(d.dstStageMask),
                    static_cast<uint32_t>(d.srcAccessMask),
                    static_cast<uint32_t>(d.dstAccessMask),
                    static_cast<uint32_t>(d.dependencyFlags),
                });
            }
            return w.write_array<qiv::gfx::vk_wire::WireSubpassDependency>(deps);
        },
        [pRenderPass](uint64_t id) { *pRenderPass = from_wire_id<VkRenderPass>(id); });
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkCreateRenderPass2(
    VkDevice device,
    const VkRenderPassCreateInfo2* pCreateInfo,
    const VkAllocationCallbacks* /*pAllocator*/,
    VkRenderPass* pRenderPass) {
    auto* dev = reinterpret_cast<QivVkDeviceObj*>(device);
    if (dev == nullptr || pCreateInfo == nullptr || pRenderPass == nullptr ||
        pCreateInfo->subpassCount == 0u || pCreateInfo->pSubpasses == nullptr ||
        (pCreateInfo->attachmentCount > 0u && pCreateInfo->pAttachments == nullptr) ||
        (pCreateInfo->dependencyCount > 0u && pCreateInfo->pDependencies == nullptr) ||
        (pCreateInfo->correlatedViewMaskCount > 0u && pCreateInfo->pCorrelatedViewMasks == nullptr)) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    return wire_create_handle(
        dev,
        QIV_VK_OP_vkCreateRenderPass2,
        [pCreateInfo](qiv::gfx::VkWireWriter& w) {
            std::vector<qiv::gfx::vk_wire::WireAttachmentDescription> atts;
            atts.reserve(pCreateInfo->attachmentCount);
            for (uint32_t i = 0u; i < pCreateInfo->attachmentCount; ++i) {
                const auto& a = pCreateInfo->pAttachments[i];
                atts.push_back({
                    static_cast<uint32_t>(a.flags),
                    static_cast<uint32_t>(a.format),
                    static_cast<uint32_t>(a.samples),
                    static_cast<uint32_t>(a.loadOp),
                    static_cast<uint32_t>(a.storeOp),
                    static_cast<uint32_t>(a.stencilLoadOp),
                    static_cast<uint32_t>(a.stencilStoreOp),
                    static_cast<uint32_t>(a.initialLayout),
                    static_cast<uint32_t>(a.finalLayout),
                });
            }
            if (!w.write_pod<uint32_t>(static_cast<uint32_t>(pCreateInfo->flags)) ||
                !w.write_array<qiv::gfx::vk_wire::WireAttachmentDescription>(atts) ||
                !w.write_pod<uint32_t>(pCreateInfo->subpassCount)) {
                return false;
            }
            auto pack_refs2 = [](uint32_t n, const VkAttachmentReference2* src) {
                std::vector<qiv::gfx::vk_wire::WireAttachmentRef2> dst;
                dst.reserve(n);
                for (uint32_t i = 0u; i < n && src != nullptr; ++i) {
                    dst.push_back({
                        src[i].attachment,
                        static_cast<uint32_t>(src[i].layout),
                        static_cast<uint32_t>(src[i].aspectMask),
                    });
                }
                return dst;
            };
            auto pack_ref2 = [](const VkAttachmentReference2* r) {
                if (r == nullptr) {
                    return qiv::gfx::vk_wire::WireAttachmentRef2{};
                }
                return qiv::gfx::vk_wire::WireAttachmentRef2{
                    r->attachment,
                    static_cast<uint32_t>(r->layout),
                    static_cast<uint32_t>(r->aspectMask),
                };
            };
            for (uint32_t i = 0u; i < pCreateInfo->subpassCount; ++i) {
                const auto& sp = pCreateInfo->pSubpasses[i];
                if ((sp.inputAttachmentCount > 0u && sp.pInputAttachments == nullptr) ||
                    (sp.colorAttachmentCount > 0u && sp.pColorAttachments == nullptr) ||
                    (sp.preserveAttachmentCount > 0u && sp.pPreserveAttachments == nullptr)) {
                    return false;
                }
                const auto inputs = pack_refs2(sp.inputAttachmentCount, sp.pInputAttachments);
                const auto colors = pack_refs2(sp.colorAttachmentCount, sp.pColorAttachments);
                const auto resolves = pack_refs2(
                    (sp.pResolveAttachments != nullptr) ? sp.colorAttachmentCount : 0u,
                    sp.pResolveAttachments);
                const uint32_t has_ds = (sp.pDepthStencilAttachment != nullptr) ? 1u : 0u;
                const auto w_ds = pack_ref2(sp.pDepthStencilAttachment);

                const auto* ds_res = find_pnext<VkSubpassDescriptionDepthStencilResolve>(
                    sp.pNext, VK_STRUCTURE_TYPE_SUBPASS_DESCRIPTION_DEPTH_STENCIL_RESOLVE);
                const uint32_t has_ds_res =
                    (ds_res != nullptr && ds_res->pDepthStencilResolveAttachment != nullptr) ? 1u : 0u;
                const uint32_t d_mode =
                    (has_ds_res != 0u) ? static_cast<uint32_t>(ds_res->depthResolveMode) : 0u;
                const uint32_t s_mode =
                    (has_ds_res != 0u) ? static_cast<uint32_t>(ds_res->stencilResolveMode) : 0u;
                const auto w_ds_res =
                    (has_ds_res != 0u) ? pack_ref2(ds_res->pDepthStencilResolveAttachment)
                                       : qiv::gfx::vk_wire::WireAttachmentRef2{};

                if (!w.write_pod<uint32_t>(static_cast<uint32_t>(sp.flags)) ||
                    !w.write_pod<uint32_t>(static_cast<uint32_t>(sp.pipelineBindPoint)) ||
                    !w.write_pod<uint32_t>(sp.viewMask) ||
                    !w.write_array<qiv::gfx::vk_wire::WireAttachmentRef2>(inputs) ||
                    !w.write_array<qiv::gfx::vk_wire::WireAttachmentRef2>(colors) ||
                    !w.write_array<qiv::gfx::vk_wire::WireAttachmentRef2>(resolves) ||
                    !w.write_pod<uint32_t>(has_ds) ||
                    !w.write_pod(w_ds) ||
                    !w.write_pod<uint32_t>(has_ds_res) ||
                    !w.write_pod<uint32_t>(d_mode) ||
                    !w.write_pod<uint32_t>(s_mode) ||
                    !w.write_pod(w_ds_res) ||
                    !w.write_array<uint32_t>(sp.pPreserveAttachments, sp.preserveAttachmentCount)) {
                    return false;
                }
            }
            std::vector<qiv::gfx::vk_wire::WireSubpassDependency2> deps;
            deps.reserve(pCreateInfo->dependencyCount);
            for (uint32_t i = 0u; i < pCreateInfo->dependencyCount; ++i) {
                const auto& d = pCreateInfo->pDependencies[i];
                deps.push_back({
                    d.srcSubpass,
                    d.dstSubpass,
                    static_cast<uint32_t>(d.srcStageMask),
                    static_cast<uint32_t>(d.dstStageMask),
                    static_cast<uint32_t>(d.srcAccessMask),
                    static_cast<uint32_t>(d.dstAccessMask),
                    static_cast<uint32_t>(d.dependencyFlags),
                    d.viewOffset,
                });
            }
            return w.write_array<qiv::gfx::vk_wire::WireSubpassDependency2>(deps) &&
                   w.write_array<uint32_t>(
                       pCreateInfo->pCorrelatedViewMasks, pCreateInfo->correlatedViewMaskCount);
        },
        [pRenderPass](uint64_t id) { *pRenderPass = from_wire_id<VkRenderPass>(id); });
}

VKAPI_ATTR void VKAPI_CALL qiv_vkDestroyRenderPass(
    VkDevice device,
    VkRenderPass renderPass,
    const VkAllocationCallbacks* /*pAllocator*/) {
    wire_destroy_id(
        reinterpret_cast<QivVkDeviceObj*>(device), QIV_VK_OP_vkDestroyRenderPass, renderPass);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkGetRenderAreaGranularity(
    VkDevice /*device*/,
    VkRenderPass /*renderPass*/,
    VkExtent2D* pGranularity) {
    if (pGranularity != nullptr) {
        *pGranularity = {1u, 1u};
    }
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkCreateFramebuffer(
    VkDevice device,
    const VkFramebufferCreateInfo* pCreateInfo,
    const VkAllocationCallbacks* /*pAllocator*/,
    VkFramebuffer* pFramebuffer) {
    auto* dev = reinterpret_cast<QivVkDeviceObj*>(device);
    if (dev == nullptr || pCreateInfo == nullptr || pFramebuffer == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    const bool imageless = (pCreateInfo->flags & VK_FRAMEBUFFER_CREATE_IMAGELESS_BIT) != 0u;
    return wire_create_handle(
        dev,
        QIV_VK_OP_vkCreateFramebuffer,
        [&](qiv::gfx::VkWireWriter& w) {
            std::vector<uint64_t> view_ids;
            if (!imageless && pCreateInfo->attachmentCount > 0u) {
                if (pCreateInfo->pAttachments == nullptr) {
                    return false;
                }
                view_ids.reserve(pCreateInfo->attachmentCount);
                for (uint32_t i = 0u; i < pCreateInfo->attachmentCount; ++i) {
                    view_ids.push_back(to_wire_id(pCreateInfo->pAttachments[i]));
                }
            }
            if (!w.write_pod<uint32_t>(static_cast<uint32_t>(pCreateInfo->flags)) ||
                !w.write_pod<uint64_t>(to_wire_id(pCreateInfo->renderPass)) ||
                !w.write_pod<uint32_t>(pCreateInfo->width) ||
                !w.write_pod<uint32_t>(pCreateInfo->height) ||
                !w.write_pod<uint32_t>(pCreateInfo->layers) ||
                !w.write_array<uint64_t>(view_ids)) {
                return false;
            }
            if (imageless) {
                const auto* atts = find_pnext<VkFramebufferAttachmentsCreateInfo>(
                    pCreateInfo->pNext, VK_STRUCTURE_TYPE_FRAMEBUFFER_ATTACHMENTS_CREATE_INFO);
                const uint32_t cnt = (atts != nullptr) ? atts->attachmentImageInfoCount : 0u;
                if (cnt > 0u && (atts == nullptr || atts->pAttachmentImageInfos == nullptr)) {
                    return false;
                }
                if (!w.write_pod<uint32_t>(cnt)) {
                    return false;
                }
                for (uint32_t i = 0u; i < cnt; ++i) {
                    const auto& ai = atts->pAttachmentImageInfos[i];
                    if (ai.viewFormatCount > 0u && ai.pViewFormats == nullptr) {
                        return false;
                    }
                    std::vector<uint32_t> fmts;
                    fmts.reserve(ai.viewFormatCount);
                    for (uint32_t f = 0u; f < ai.viewFormatCount; ++f) {
                        fmts.push_back(static_cast<uint32_t>(ai.pViewFormats[f]));
                    }
                    if (!w.write_pod<uint32_t>(static_cast<uint32_t>(ai.flags)) ||
                        !w.write_pod<uint32_t>(static_cast<uint32_t>(ai.usage)) ||
                        !w.write_pod<uint32_t>(ai.width) ||
                        !w.write_pod<uint32_t>(ai.height) ||
                        !w.write_pod<uint32_t>(ai.layerCount) ||
                        !w.write_array<uint32_t>(fmts)) {
                        return false;
                    }
                }
            }
            return true;
        },
        [pFramebuffer](uint64_t id) { *pFramebuffer = from_wire_id<VkFramebuffer>(id); });
}

VKAPI_ATTR void VKAPI_CALL qiv_vkDestroyFramebuffer(
    VkDevice device,
    VkFramebuffer framebuffer,
    const VkAllocationCallbacks* /*pAllocator*/) {
    wire_destroy_id(
        reinterpret_cast<QivVkDeviceObj*>(device), QIV_VK_OP_vkDestroyFramebuffer, framebuffer);
}

[[nodiscard]] bool write_shader_stage(
    qiv::gfx::VkWireWriter& w,
    const VkPipelineShaderStageCreateInfo& st) {
    const std::string_view entry_name = (st.pName != nullptr) ? st.pName : "main";
    const uint32_t has_spec = (st.pSpecializationInfo != nullptr) ? 1u : 0u;
    if (!w.write_pod<uint32_t>(static_cast<uint32_t>(st.flags)) ||
        !w.write_pod<uint32_t>(static_cast<uint32_t>(st.stage)) ||
        !w.write_pod<uint64_t>(to_wire_id(st.module)) ||
        !w.write_string(entry_name) ||
        !w.write_pod<uint32_t>(has_spec)) {
        return false;
    }
    if (has_spec != 0u) {
        const VkSpecializationInfo& sp = *st.pSpecializationInfo;
        if ((sp.mapEntryCount > 0u && sp.pMapEntries == nullptr) ||
            (sp.dataSize > 0u && sp.pData == nullptr)) {
            return false;
        }
        std::vector<qiv::gfx::vk_wire::WireSpecMapEntry> entries;
        entries.reserve(sp.mapEntryCount);
        for (uint32_t i = 0u; i < sp.mapEntryCount; ++i) {
            entries.push_back({
                sp.pMapEntries[i].constantID,
                sp.pMapEntries[i].offset,
                static_cast<uint32_t>(sp.pMapEntries[i].size),
                0u,
            });
        }
        if (!w.write_array<qiv::gfx::vk_wire::WireSpecMapEntry>(entries) ||
            !w.write_bytes(sp.pData, sp.dataSize)) {
            return false;
        }
    }
    return true;
}

void mark_pipeline_creation_feedback(const void* pNext) noexcept {
    if (const auto* fb = find_pnext<VkPipelineCreationFeedbackCreateInfo>(
            pNext, VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO);
        fb != nullptr) {
        if (fb->pPipelineCreationFeedback != nullptr) {
            fb->pPipelineCreationFeedback->flags = VK_PIPELINE_CREATION_FEEDBACK_VALID_BIT;
            fb->pPipelineCreationFeedback->duration = 0ULL;
        }
        for (uint32_t i = 0u;
             i < fb->pipelineStageCreationFeedbackCount &&
             fb->pPipelineStageCreationFeedbacks != nullptr;
             ++i) {
            fb->pPipelineStageCreationFeedbacks[i].flags = VK_PIPELINE_CREATION_FEEDBACK_VALID_BIT;
            fb->pPipelineStageCreationFeedbacks[i].duration = 0ULL;
        }
    }
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkCreateComputePipelines(
    VkDevice device,
    VkPipelineCache pipelineCache,
    uint32_t createInfoCount,
    const VkComputePipelineCreateInfo* pCreateInfos,
    const VkAllocationCallbacks* /*pAllocator*/,
    VkPipeline* pPipelines) {
    auto* dev = reinterpret_cast<QivVkDeviceObj*>(device);
    if (dev == nullptr || createInfoCount == 0u || pCreateInfos == nullptr ||
        pPipelines == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    std::vector<uint64_t> ids;
    const VkResult res = wire_transact(
        dev,
        QIV_VK_OP_vkCreateComputePipelines,
        [&](qiv::gfx::VkWireWriter& w) {
            if (!w.write_pod<uint64_t>(to_wire_id(pipelineCache)) ||
                !w.write_pod<uint32_t>(createInfoCount)) {
                return false;
            }
            for (uint32_t i = 0u; i < createInfoCount; ++i) {
                const auto& ci = pCreateInfos[i];
                if (!w.write_pod<uint32_t>(static_cast<uint32_t>(ci.flags)) ||
                    !write_shader_stage(w, ci.stage) ||
                    !w.write_pod<uint64_t>(to_wire_id(ci.layout)) ||
                    !w.write_pod<uint64_t>(to_wire_id(ci.basePipelineHandle)) ||
                    !w.write_pod<int32_t>(ci.basePipelineIndex)) {
                    return false;
                }
            }
            return true;
        },
        [&](VkResult vres, qiv::gfx::VkWireReader& rr) {
            if (vres != VK_SUCCESS) {
                return true;
            }
            return rr.read_array<uint64_t>(ids, createInfoCount) && rr.at_end() &&
                   ids.size() == createInfoCount;
        });
    if (res != VK_SUCCESS) {
        for (uint32_t i = 0u; i < createInfoCount; ++i) {
            pPipelines[i] = VK_NULL_HANDLE;
        }
        return res;
    }
    for (uint32_t i = 0u; i < createInfoCount; ++i) {
        pPipelines[i] = from_wire_id<VkPipeline>(ids[i]);
        mark_pipeline_creation_feedback(pCreateInfos[i].pNext);
    }
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkCreateGraphicsPipelines(
    VkDevice device,
    VkPipelineCache pipelineCache,
    uint32_t createInfoCount,
    const VkGraphicsPipelineCreateInfo* pCreateInfos,
    const VkAllocationCallbacks* /*pAllocator*/,
    VkPipeline* pPipelines) {
    auto* dev = reinterpret_cast<QivVkDeviceObj*>(device);
    if (dev == nullptr || createInfoCount == 0u || pCreateInfos == nullptr ||
        pPipelines == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    std::vector<uint64_t> ids;
    const VkResult res = wire_transact(
        dev,
        QIV_VK_OP_vkCreateGraphicsPipelines,
        [&](qiv::gfx::VkWireWriter& w) {
            if (!w.write_pod<uint64_t>(to_wire_id(pipelineCache)) ||
                !w.write_pod<uint32_t>(createInfoCount)) {
                return false;
            }
            for (uint32_t i = 0u; i < createInfoCount; ++i) {
                const auto& ci = pCreateInfos[i];
                if (ci.stageCount == 0u || ci.pStages == nullptr) {
                    return false;
                }
                if (!w.write_pod<uint32_t>(static_cast<uint32_t>(ci.flags)) ||
                    !w.write_pod<uint32_t>(ci.stageCount)) {
                    return false;
                }
                for (uint32_t s = 0u; s < ci.stageCount; ++s) {
                    if (!write_shader_stage(w, ci.pStages[s])) {
                        return false;
                    }
                }

                // VertexInput
                if (!w.write_pod<uint8_t>(ci.pVertexInputState != nullptr ? 1u : 0u)) {
                    return false;
                }
                if (ci.pVertexInputState != nullptr) {
                    const auto& vi = *ci.pVertexInputState;
                    std::vector<qiv::gfx::vk_wire::WireVertexInputBinding> wb;
                    wb.reserve(vi.vertexBindingDescriptionCount);
                    for (uint32_t k = 0u;
                         k < vi.vertexBindingDescriptionCount &&
                         vi.pVertexBindingDescriptions != nullptr;
                         ++k) {
                        const auto& b = vi.pVertexBindingDescriptions[k];
                        wb.push_back({b.binding, b.stride, static_cast<uint32_t>(b.inputRate)});
                    }
                    std::vector<qiv::gfx::vk_wire::WireVertexInputAttribute> wa;
                    wa.reserve(vi.vertexAttributeDescriptionCount);
                    for (uint32_t k = 0u;
                         k < vi.vertexAttributeDescriptionCount &&
                         vi.pVertexAttributeDescriptions != nullptr;
                         ++k) {
                        const auto& a = vi.pVertexAttributeDescriptions[k];
                        wa.push_back(
                            {a.location, a.binding, static_cast<uint32_t>(a.format), a.offset});
                    }
                    if (!w.write_pod<uint32_t>(static_cast<uint32_t>(vi.flags)) ||
                        !w.write_array<qiv::gfx::vk_wire::WireVertexInputBinding>(wb) ||
                        !w.write_array<qiv::gfx::vk_wire::WireVertexInputAttribute>(wa)) {
                        return false;
                    }
                }

                // InputAssembly
                if (!w.write_pod<uint8_t>(ci.pInputAssemblyState != nullptr ? 1u : 0u)) {
                    return false;
                }
                if (ci.pInputAssemblyState != nullptr) {
                    const auto& ia = *ci.pInputAssemblyState;
                    if (!w.write_pod<uint32_t>(static_cast<uint32_t>(ia.flags)) ||
                        !w.write_pod<uint32_t>(static_cast<uint32_t>(ia.topology)) ||
                        !w.write_pod<uint32_t>(ia.primitiveRestartEnable != VK_FALSE ? 1u : 0u)) {
                        return false;
                    }
                }

                // Tessellation
                if (!w.write_pod<uint8_t>(ci.pTessellationState != nullptr ? 1u : 0u)) {
                    return false;
                }
                if (ci.pTessellationState != nullptr) {
                    if (!w.write_pod<uint32_t>(static_cast<uint32_t>(ci.pTessellationState->flags)) ||
                        !w.write_pod<uint32_t>(ci.pTessellationState->patchControlPoints)) {
                        return false;
                    }
                }

                // Viewport
                if (!w.write_pod<uint8_t>(ci.pViewportState != nullptr ? 1u : 0u)) {
                    return false;
                }
                if (ci.pViewportState != nullptr) {
                    const auto& vp = *ci.pViewportState;
                    std::vector<qiv::gfx::vk_wire::WireViewport> w_vps;
                    if (vp.pViewports != nullptr) {
                        w_vps.reserve(vp.viewportCount);
                        for (uint32_t k = 0u; k < vp.viewportCount; ++k) {
                            const auto& v = vp.pViewports[k];
                            w_vps.push_back(
                                {v.x, v.y, v.width, v.height, v.minDepth, v.maxDepth});
                        }
                    }
                    std::vector<qiv::gfx::vk_wire::WireRect2D> w_scs;
                    if (vp.pScissors != nullptr) {
                        w_scs.reserve(vp.scissorCount);
                        for (uint32_t k = 0u; k < vp.scissorCount; ++k) {
                            const auto& r = vp.pScissors[k];
                            w_scs.push_back(
                                {r.offset.x, r.offset.y, r.extent.width, r.extent.height});
                        }
                    }
                    if (!w.write_pod<uint32_t>(static_cast<uint32_t>(vp.flags)) ||
                        !w.write_pod<uint32_t>(vp.viewportCount) ||
                        !w.write_array<qiv::gfx::vk_wire::WireViewport>(w_vps) ||
                        !w.write_pod<uint32_t>(vp.scissorCount) ||
                        !w.write_array<qiv::gfx::vk_wire::WireRect2D>(w_scs)) {
                        return false;
                    }
                }

                // Rasterization
                if (!w.write_pod<uint8_t>(ci.pRasterizationState != nullptr ? 1u : 0u)) {
                    return false;
                }
                if (ci.pRasterizationState != nullptr) {
                    const auto& rs = *ci.pRasterizationState;
                    if (!w.write_pod<uint32_t>(static_cast<uint32_t>(rs.flags)) ||
                        !w.write_pod<uint32_t>(rs.depthClampEnable != VK_FALSE ? 1u : 0u) ||
                        !w.write_pod<uint32_t>(rs.rasterizerDiscardEnable != VK_FALSE ? 1u : 0u) ||
                        !w.write_pod<uint32_t>(static_cast<uint32_t>(rs.polygonMode)) ||
                        !w.write_pod<uint32_t>(static_cast<uint32_t>(rs.cullMode)) ||
                        !w.write_pod<uint32_t>(static_cast<uint32_t>(rs.frontFace)) ||
                        !w.write_pod<uint32_t>(rs.depthBiasEnable != VK_FALSE ? 1u : 0u) ||
                        !w.write_pod<float>(rs.depthBiasConstantFactor) ||
                        !w.write_pod<float>(rs.depthBiasClamp) ||
                        !w.write_pod<float>(rs.depthBiasSlopeFactor) ||
                        !w.write_pod<float>(rs.lineWidth)) {
                        return false;
                    }
                }

                // Multisample
                if (!w.write_pod<uint8_t>(ci.pMultisampleState != nullptr ? 1u : 0u)) {
                    return false;
                }
                if (ci.pMultisampleState != nullptr) {
                    const auto& ms = *ci.pMultisampleState;
                    std::vector<uint32_t> masks;
                    if (ms.pSampleMask != nullptr) {
                        const uint32_t words =
                            std::max(1u, (static_cast<uint32_t>(ms.rasterizationSamples) + 31u) / 32u);
                        masks.assign(ms.pSampleMask, ms.pSampleMask + words);
                    }
                    if (!w.write_pod<uint32_t>(static_cast<uint32_t>(ms.flags)) ||
                        !w.write_pod<uint32_t>(static_cast<uint32_t>(ms.rasterizationSamples)) ||
                        !w.write_pod<uint32_t>(ms.sampleShadingEnable != VK_FALSE ? 1u : 0u) ||
                        !w.write_pod<float>(ms.minSampleShading) ||
                        !w.write_pod<uint32_t>(ms.alphaToCoverageEnable != VK_FALSE ? 1u : 0u) ||
                        !w.write_pod<uint32_t>(ms.alphaToOneEnable != VK_FALSE ? 1u : 0u) ||
                        !w.write_array<uint32_t>(masks)) {
                        return false;
                    }
                }

                // DepthStencil
                if (!w.write_pod<uint8_t>(ci.pDepthStencilState != nullptr ? 1u : 0u)) {
                    return false;
                }
                if (ci.pDepthStencilState != nullptr) {
                    const auto& ds = *ci.pDepthStencilState;
                    auto pack_st = [](const VkStencilOpState& s) {
                        return qiv::gfx::vk_wire::WireStencilOpState{
                            static_cast<uint32_t>(s.failOp),
                            static_cast<uint32_t>(s.passOp),
                            static_cast<uint32_t>(s.depthFailOp),
                            static_cast<uint32_t>(s.compareOp),
                            s.compareMask,
                            s.writeMask,
                            s.reference,
                        };
                    };
                    if (!w.write_pod<uint32_t>(static_cast<uint32_t>(ds.flags)) ||
                        !w.write_pod<uint32_t>(ds.depthTestEnable != VK_FALSE ? 1u : 0u) ||
                        !w.write_pod<uint32_t>(ds.depthWriteEnable != VK_FALSE ? 1u : 0u) ||
                        !w.write_pod<uint32_t>(static_cast<uint32_t>(ds.depthCompareOp)) ||
                        !w.write_pod<uint32_t>(ds.depthBoundsTestEnable != VK_FALSE ? 1u : 0u) ||
                        !w.write_pod<uint32_t>(ds.stencilTestEnable != VK_FALSE ? 1u : 0u) ||
                        !w.write_pod(pack_st(ds.front)) ||
                        !w.write_pod(pack_st(ds.back)) ||
                        !w.write_pod<float>(ds.minDepthBounds) ||
                        !w.write_pod<float>(ds.maxDepthBounds)) {
                        return false;
                    }
                }

                // ColorBlend
                if (!w.write_pod<uint8_t>(ci.pColorBlendState != nullptr ? 1u : 0u)) {
                    return false;
                }
                if (ci.pColorBlendState != nullptr) {
                    const auto& cb = *ci.pColorBlendState;
                    std::vector<qiv::gfx::vk_wire::WireColorBlendAttachment> atts;
                    atts.reserve(cb.attachmentCount);
                    for (uint32_t k = 0u; k < cb.attachmentCount && cb.pAttachments != nullptr; ++k) {
                        const auto& a = cb.pAttachments[k];
                        atts.push_back({
                            a.blendEnable != VK_FALSE ? 1u : 0u,
                            static_cast<uint32_t>(a.srcColorBlendFactor),
                            static_cast<uint32_t>(a.dstColorBlendFactor),
                            static_cast<uint32_t>(a.colorBlendOp),
                            static_cast<uint32_t>(a.srcAlphaBlendFactor),
                            static_cast<uint32_t>(a.dstAlphaBlendFactor),
                            static_cast<uint32_t>(a.alphaBlendOp),
                            static_cast<uint32_t>(a.colorWriteMask),
                        });
                    }
                    if (!w.write_pod<uint32_t>(static_cast<uint32_t>(cb.flags)) ||
                        !w.write_pod<uint32_t>(cb.logicOpEnable != VK_FALSE ? 1u : 0u) ||
                        !w.write_pod<uint32_t>(static_cast<uint32_t>(cb.logicOp)) ||
                        !w.write_raw(cb.blendConstants, sizeof(cb.blendConstants)) ||
                        !w.write_array<qiv::gfx::vk_wire::WireColorBlendAttachment>(atts)) {
                        return false;
                    }
                }

                // DynamicState
                if (!w.write_pod<uint8_t>(ci.pDynamicState != nullptr ? 1u : 0u)) {
                    return false;
                }
                if (ci.pDynamicState != nullptr) {
                    const auto& dyn = *ci.pDynamicState;
                    std::vector<uint32_t> states;
                    states.reserve(dyn.dynamicStateCount);
                    for (uint32_t k = 0u;
                         k < dyn.dynamicStateCount && dyn.pDynamicStates != nullptr;
                         ++k) {
                        states.push_back(static_cast<uint32_t>(dyn.pDynamicStates[k]));
                    }
                    if (!w.write_pod<uint32_t>(static_cast<uint32_t>(dyn.flags)) ||
                        !w.write_array<uint32_t>(states)) {
                        return false;
                    }
                }

                const auto* ren = find_pnext<VkPipelineRenderingCreateInfo>(
                    ci.pNext, VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO);
                const uint8_t has_ren = (ren != nullptr) ? 1u : 0u;
                if (!w.write_pod<uint64_t>(to_wire_id(ci.layout)) ||
                    !w.write_pod<uint64_t>(to_wire_id(ci.renderPass)) ||
                    !w.write_pod<uint32_t>(ci.subpass) ||
                    !w.write_pod<uint64_t>(to_wire_id(ci.basePipelineHandle)) ||
                    !w.write_pod<int32_t>(ci.basePipelineIndex) ||
                    !w.write_pod<uint8_t>(has_ren)) {
                    return false;
                }
                if (ren != nullptr) {
                    std::vector<uint32_t> fmts;
                    fmts.reserve(ren->colorAttachmentCount);
                    for (uint32_t k = 0u;
                         k < ren->colorAttachmentCount && ren->pColorAttachmentFormats != nullptr;
                         ++k) {
                        fmts.push_back(static_cast<uint32_t>(ren->pColorAttachmentFormats[k]));
                    }
                    if (!w.write_pod<uint32_t>(ren->viewMask) ||
                        !w.write_array<uint32_t>(fmts) ||
                        !w.write_pod<uint32_t>(static_cast<uint32_t>(ren->depthAttachmentFormat)) ||
                        !w.write_pod<uint32_t>(static_cast<uint32_t>(ren->stencilAttachmentFormat))) {
                        return false;
                    }
                }
            }
            return true;
        },
        [&](VkResult vres, qiv::gfx::VkWireReader& rr) {
            if (vres != VK_SUCCESS) {
                return true;
            }
            return rr.read_array<uint64_t>(ids, createInfoCount) && rr.at_end() &&
                   ids.size() == createInfoCount;
        });
    if (res != VK_SUCCESS) {
        for (uint32_t i = 0u; i < createInfoCount; ++i) {
            pPipelines[i] = VK_NULL_HANDLE;
        }
        return res;
    }
    for (uint32_t i = 0u; i < createInfoCount; ++i) {
        pPipelines[i] = from_wire_id<VkPipeline>(ids[i]);
        mark_pipeline_creation_feedback(pCreateInfos[i].pNext);
    }
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL qiv_vkDestroyPipeline(
    VkDevice device,
    VkPipeline pipeline,
    const VkAllocationCallbacks* /*pAllocator*/) {
    wire_destroy_id(reinterpret_cast<QivVkDeviceObj*>(device), QIV_VK_OP_vkDestroyPipeline, pipeline);
}

// =========================================================================
// Guest-Local Private Data (VK_EXT_private_data / Vulkan 1.3 privateData)
// =========================================================================

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkCreatePrivateDataSlot(
    VkDevice device,
    const VkPrivateDataSlotCreateInfo* /*pCreateInfo*/,
    const VkAllocationCallbacks* /*pAllocator*/,
    VkPrivateDataSlot* pPrivateDataSlot) {
    auto* dev = reinterpret_cast<QivVkDeviceObj*>(device);
    if (dev == nullptr || pPrivateDataSlot == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    const uint64_t slot_id = dev->private_data.create_slot();
    *pPrivateDataSlot = from_wire_id<VkPrivateDataSlot>(slot_id);
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL qiv_vkDestroyPrivateDataSlot(
    VkDevice device,
    VkPrivateDataSlot privateDataSlot,
    const VkAllocationCallbacks* /*pAllocator*/) {
    auto* dev = reinterpret_cast<QivVkDeviceObj*>(device);
    if (dev != nullptr && privateDataSlot != VK_NULL_HANDLE) {
        (void)dev->private_data.destroy_slot(to_wire_id(privateDataSlot));
    }
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkSetPrivateData(
    VkDevice device,
    VkObjectType objectType,
    uint64_t objectHandle,
    VkPrivateDataSlot privateDataSlot,
    uint64_t data) {
    auto* dev = reinterpret_cast<QivVkDeviceObj*>(device);
    if (dev == nullptr || privateDataSlot == VK_NULL_HANDLE) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    return dev->private_data.set_data(
               static_cast<uint32_t>(objectType),
               objectHandle,
               to_wire_id(privateDataSlot),
               data)
               ? VK_SUCCESS
               : VK_ERROR_INITIALIZATION_FAILED;
}

VKAPI_ATTR void VKAPI_CALL qiv_vkGetPrivateData(
    VkDevice device,
    VkObjectType objectType,
    uint64_t objectHandle,
    VkPrivateDataSlot privateDataSlot,
    uint64_t* pData) {
    if (pData == nullptr) {
        return;
    }
    auto* dev = reinterpret_cast<QivVkDeviceObj*>(device);
    if (dev == nullptr || privateDataSlot == VK_NULL_HANDLE) {
        *pData = 0ULL;
        return;
    }
    *pData = dev->private_data.get_data(
        static_cast<uint32_t>(objectType), objectHandle, to_wire_id(privateDataSlot));
}

// =========================================================================
// Command Pools & Command Buffers
// =========================================================================

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkCreateCommandPool(
    VkDevice device,
    const VkCommandPoolCreateInfo* pCreateInfo,
    const VkAllocationCallbacks* /*pAllocator*/,
    VkCommandPool* pCommandPool) {
    auto* dev = reinterpret_cast<QivVkDeviceObj*>(device);
    if (dev == nullptr || pCreateInfo == nullptr || pCommandPool == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    return wire_create_handle(
        dev,
        QIV_VK_OP_vkCreateCommandPool,
        [pCreateInfo](qiv::gfx::VkWireWriter& w) {
            return w.write_pod<uint32_t>(static_cast<uint32_t>(pCreateInfo->flags)) &&
                   w.write_pod<uint32_t>(pCreateInfo->queueFamilyIndex);
        },
        [pCommandPool](uint64_t id) { *pCommandPool = from_wire_id<VkCommandPool>(id); });
}

VKAPI_ATTR void VKAPI_CALL qiv_vkDestroyCommandPool(
    VkDevice device,
    VkCommandPool commandPool,
    const VkAllocationCallbacks* /*pAllocator*/) {
    auto* dev = reinterpret_cast<QivVkDeviceObj*>(device);
    if (dev == nullptr || commandPool == VK_NULL_HANDLE) {
        return;
    }
    const uint64_t pool_id = to_wire_id(commandPool);
    {
        std::lock_guard lock(dev->state_mutex);
        for (auto it = dev->live_cmd_buffers.begin(); it != dev->live_cmd_buffers.end();) {
            QivVkCmdBufferObj* cb = *it;
            if (cb != nullptr && cb->pool_id == pool_id) {
                it = dev->live_cmd_buffers.erase(it);
                delete cb;
            } else {
                ++it;
            }
        }
    }
    wire_destroy_id(dev, QIV_VK_OP_vkDestroyCommandPool, commandPool);
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkResetCommandPool(
    VkDevice device,
    VkCommandPool commandPool,
    VkCommandPoolResetFlags flags) {
    auto* dev = reinterpret_cast<QivVkDeviceObj*>(device);
    if (dev == nullptr || commandPool == VK_NULL_HANDLE) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    const uint64_t pool_id = to_wire_id(commandPool);
    {
        std::lock_guard lock(dev->state_mutex);
        for (QivVkCmdBufferObj* cb : dev->live_cmd_buffers) {
            if (cb != nullptr && cb->pool_id == pool_id) {
                cb->recorder.reset();
            }
        }
    }
    return wire_status(
        dev,
        QIV_VK_OP_vkResetCommandPool,
        [pool_id, flags](qiv::gfx::VkWireWriter& w) {
            return w.write_pod<uint64_t>(pool_id) &&
                   w.write_pod<uint32_t>(static_cast<uint32_t>(flags));
        });
}

VKAPI_ATTR void VKAPI_CALL qiv_vkTrimCommandPool(
    VkDevice /*device*/,
    VkCommandPool /*commandPool*/,
    VkCommandPoolTrimFlags /*flags*/) {}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkAllocateCommandBuffers(
    VkDevice device,
    const VkCommandBufferAllocateInfo* pAllocateInfo,
    VkCommandBuffer* pCommandBuffers) {
    auto* dev = reinterpret_cast<QivVkDeviceObj*>(device);
    if (dev == nullptr || pAllocateInfo == nullptr || pCommandBuffers == nullptr ||
        pAllocateInfo->commandBufferCount == 0u) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    const uint64_t pool_id = to_wire_id(pAllocateInfo->commandPool);
    std::vector<uint64_t> host_ids;
    const VkResult res = wire_transact(
        dev,
        QIV_VK_OP_vkAllocateCommandBuffers,
        [&](qiv::gfx::VkWireWriter& w) {
            return w.write_pod<uint64_t>(pool_id) &&
                   w.write_pod<uint32_t>(static_cast<uint32_t>(pAllocateInfo->level)) &&
                   w.write_pod<uint32_t>(pAllocateInfo->commandBufferCount);
        },
        [&](VkResult vres, qiv::gfx::VkWireReader& rr) {
            if (vres != VK_SUCCESS) {
                return true;
            }
            return rr.read_array<uint64_t>(host_ids, pAllocateInfo->commandBufferCount) &&
                   rr.at_end() && host_ids.size() == pAllocateInfo->commandBufferCount;
        });
    if (res != VK_SUCCESS) {
        return res;
    }

    std::vector<QivVkCmdBufferObj*> allocated;
    allocated.reserve(host_ids.size());
    for (uint32_t i = 0u; i < pAllocateInfo->commandBufferCount; ++i) {
        auto* cb = new (std::nothrow) QivVkCmdBufferObj{};
        if (cb == nullptr) {
            for (QivVkCmdBufferObj* partial : allocated) {
                delete partial;
            }
            for (uint32_t j = 0u; j < i; ++j) {
                pCommandBuffers[j] = VK_NULL_HANDLE;
            }
            (void)wire_status(
                dev,
                QIV_VK_OP_vkFreeCommandBuffers,
                [pool_id, &host_ids](qiv::gfx::VkWireWriter& w) {
                    return w.write_pod<uint64_t>(pool_id) && w.write_array<uint64_t>(host_ids);
                });
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }
        cb->dispatch.magic = HWVULKAN_DISPATCH_MAGIC;
        cb->device = dev;
        cb->host_cb_id = host_ids[i];
        cb->pool_id = pool_id;
        cb->level = pAllocateInfo->level;
        cb->recorder.set_cmd_buf_resolver(resolve_cmd_buf_id);
        allocated.push_back(cb);
        pCommandBuffers[i] = reinterpret_cast<VkCommandBuffer>(cb);
    }

    std::lock_guard lock(dev->state_mutex);
    dev->live_cmd_buffers.insert(allocated.begin(), allocated.end());
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL qiv_vkFreeCommandBuffers(
    VkDevice device,
    VkCommandPool commandPool,
    uint32_t commandBufferCount,
    const VkCommandBuffer* pCommandBuffers) {
    auto* dev = reinterpret_cast<QivVkDeviceObj*>(device);
    if (dev == nullptr || pCommandBuffers == nullptr || commandBufferCount == 0u) {
        return;
    }
    std::vector<uint64_t> host_ids;
    host_ids.reserve(commandBufferCount);
    {
        std::lock_guard lock(dev->state_mutex);
        for (uint32_t i = 0u; i < commandBufferCount; ++i) {
            auto* cb = reinterpret_cast<QivVkCmdBufferObj*>(pCommandBuffers[i]);
            if (cb == nullptr) {
                continue;
            }
            if (cb->host_cb_id != 0ULL) {
                host_ids.push_back(cb->host_cb_id);
            }
            dev->live_cmd_buffers.erase(cb);
            delete cb;
        }
    }
    if (!host_ids.empty()) {
        (void)wire_status(
            dev,
            QIV_VK_OP_vkFreeCommandBuffers,
            [commandPool, &host_ids](qiv::gfx::VkWireWriter& w) {
                return w.write_pod<uint64_t>(to_wire_id(commandPool)) &&
                       w.write_array<uint64_t>(host_ids);
            });
    }
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkBeginCommandBuffer(
    VkCommandBuffer commandBuffer,
    const VkCommandBufferBeginInfo* pBeginInfo) {
    auto* cb = reinterpret_cast<QivVkCmdBufferObj*>(commandBuffer);
    if (cb == nullptr || cb->device == nullptr || pBeginInfo == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    return cb->recorder.begin(pBeginInfo->flags, pBeginInfo->pInheritanceInfo)
               ? VK_SUCCESS
               : VK_ERROR_INITIALIZATION_FAILED;
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkEndCommandBuffer(VkCommandBuffer commandBuffer) {
    auto* cb = reinterpret_cast<QivVkCmdBufferObj*>(commandBuffer);
    if (cb == nullptr || cb->device == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (!cb->recorder.end()) {
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    const uint64_t sync_id = cb->device->next_sync_id.fetch_add(1ULL, std::memory_order_relaxed);
    const std::vector<uint8_t> pkt = cb->recorder.build_blob_packet(cb->host_cb_id, sync_id);
    if (pkt.empty()) {
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    QivVkReplyHeader rhdr{};
    std::vector<uint8_t> payload;
    if (!cb->device->conn.transact(pkt, rhdr, payload)) {
        return VK_ERROR_DEVICE_LOST;
    }
    return static_cast<VkResult>(rhdr.vk_result);
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkResetCommandBuffer(
    VkCommandBuffer commandBuffer,
    VkCommandBufferResetFlags /*flags*/) {
    auto* cb = reinterpret_cast<QivVkCmdBufferObj*>(commandBuffer);
    if (cb == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    cb->recorder.reset();
    return VK_SUCCESS;
}

// =========================================================================
// Recorded vkCmd* Entrypoints
// =========================================================================

#define QIV_CMD_REC(commandBuffer)                                 \
    auto* qiv_cb = reinterpret_cast<QivVkCmdBufferObj*>(commandBuffer); \
    if (qiv_cb == nullptr) return;                                 \
    qiv::vk::QivVkCmdRecorder& rec = qiv_cb->recorder

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdBindPipeline(
    VkCommandBuffer commandBuffer,
    VkPipelineBindPoint pipelineBindPoint,
    VkPipeline pipeline) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_bind_pipeline(pipelineBindPoint, pipeline);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdSetViewport(
    VkCommandBuffer commandBuffer,
    uint32_t firstViewport,
    uint32_t viewportCount,
    const VkViewport* pViewports) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_set_viewport(firstViewport, viewportCount, pViewports);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdSetScissor(
    VkCommandBuffer commandBuffer,
    uint32_t firstScissor,
    uint32_t scissorCount,
    const VkRect2D* pScissors) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_set_scissor(firstScissor, scissorCount, pScissors);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdSetLineWidth(VkCommandBuffer commandBuffer, float lineWidth) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_set_line_width(lineWidth);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdSetDepthBias(
    VkCommandBuffer commandBuffer,
    float depthBiasConstantFactor,
    float depthBiasClamp,
    float depthBiasSlopeFactor) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_set_depth_bias(depthBiasConstantFactor, depthBiasClamp, depthBiasSlopeFactor);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdSetBlendConstants(
    VkCommandBuffer commandBuffer,
    const float blendConstants[4]) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_set_blend_constants(blendConstants);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdSetDepthBounds(
    VkCommandBuffer commandBuffer,
    float minDepthBounds,
    float maxDepthBounds) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_set_depth_bounds(minDepthBounds, maxDepthBounds);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdSetStencilCompareMask(
    VkCommandBuffer commandBuffer,
    VkStencilFaceFlags faceMask,
    uint32_t compareMask) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_set_stencil_compare_mask(faceMask, compareMask);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdSetStencilWriteMask(
    VkCommandBuffer commandBuffer,
    VkStencilFaceFlags faceMask,
    uint32_t writeMask) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_set_stencil_write_mask(faceMask, writeMask);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdSetStencilReference(
    VkCommandBuffer commandBuffer,
    VkStencilFaceFlags faceMask,
    uint32_t reference) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_set_stencil_reference(faceMask, reference);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdBindDescriptorSets(
    VkCommandBuffer commandBuffer,
    VkPipelineBindPoint pipelineBindPoint,
    VkPipelineLayout layout,
    uint32_t firstSet,
    uint32_t descriptorSetCount,
    const VkDescriptorSet* pDescriptorSets,
    uint32_t dynamicOffsetCount,
    const uint32_t* pDynamicOffsets) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_bind_descriptor_sets(
        pipelineBindPoint, layout, firstSet, descriptorSetCount, pDescriptorSets,
        dynamicOffsetCount, pDynamicOffsets);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdBindIndexBuffer(
    VkCommandBuffer commandBuffer,
    VkBuffer buffer,
    VkDeviceSize offset,
    VkIndexType indexType) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_bind_index_buffer(buffer, offset, indexType);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdBindVertexBuffers(
    VkCommandBuffer commandBuffer,
    uint32_t firstBinding,
    uint32_t bindingCount,
    const VkBuffer* pBuffers,
    const VkDeviceSize* pOffsets) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_bind_vertex_buffers(firstBinding, bindingCount, pBuffers, pOffsets);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdDraw(
    VkCommandBuffer commandBuffer,
    uint32_t vertexCount,
    uint32_t instanceCount,
    uint32_t firstVertex,
    uint32_t firstInstance) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_draw(vertexCount, instanceCount, firstVertex, firstInstance);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdDrawIndexed(
    VkCommandBuffer commandBuffer,
    uint32_t indexCount,
    uint32_t instanceCount,
    uint32_t firstIndex,
    int32_t vertexOffset,
    uint32_t firstInstance) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_draw_indexed(indexCount, instanceCount, firstIndex, vertexOffset, firstInstance);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdDrawIndirect(
    VkCommandBuffer commandBuffer,
    VkBuffer buffer,
    VkDeviceSize offset,
    uint32_t drawCount,
    uint32_t stride) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_draw_indirect(buffer, offset, drawCount, stride);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdDrawIndexedIndirect(
    VkCommandBuffer commandBuffer,
    VkBuffer buffer,
    VkDeviceSize offset,
    uint32_t drawCount,
    uint32_t stride) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_draw_indexed_indirect(buffer, offset, drawCount, stride);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdDispatch(
    VkCommandBuffer commandBuffer,
    uint32_t groupCountX,
    uint32_t groupCountY,
    uint32_t groupCountZ) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_dispatch(groupCountX, groupCountY, groupCountZ);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdDispatchIndirect(
    VkCommandBuffer commandBuffer,
    VkBuffer buffer,
    VkDeviceSize offset) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_dispatch_indirect(buffer, offset);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdCopyBuffer(
    VkCommandBuffer commandBuffer,
    VkBuffer srcBuffer,
    VkBuffer dstBuffer,
    uint32_t regionCount,
    const VkBufferCopy* pRegions) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_copy_buffer(srcBuffer, dstBuffer, regionCount, pRegions);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdCopyImage(
    VkCommandBuffer commandBuffer,
    VkImage srcImage,
    VkImageLayout srcImageLayout,
    VkImage dstImage,
    VkImageLayout dstImageLayout,
    uint32_t regionCount,
    const VkImageCopy* pRegions) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_copy_image(srcImage, srcImageLayout, dstImage, dstImageLayout, regionCount, pRegions);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdBlitImage(
    VkCommandBuffer commandBuffer,
    VkImage srcImage,
    VkImageLayout srcImageLayout,
    VkImage dstImage,
    VkImageLayout dstImageLayout,
    uint32_t regionCount,
    const VkImageBlit* pRegions,
    VkFilter filter) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_blit_image(
        srcImage, srcImageLayout, dstImage, dstImageLayout, regionCount, pRegions, filter);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdCopyBufferToImage(
    VkCommandBuffer commandBuffer,
    VkBuffer srcBuffer,
    VkImage dstImage,
    VkImageLayout dstImageLayout,
    uint32_t regionCount,
    const VkBufferImageCopy* pRegions) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_copy_buffer_to_image(srcBuffer, dstImage, dstImageLayout, regionCount, pRegions);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdCopyImageToBuffer(
    VkCommandBuffer commandBuffer,
    VkImage srcImage,
    VkImageLayout srcImageLayout,
    VkBuffer dstBuffer,
    uint32_t regionCount,
    const VkBufferImageCopy* pRegions) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_copy_image_to_buffer(srcImage, srcImageLayout, dstBuffer, regionCount, pRegions);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdUpdateBuffer(
    VkCommandBuffer commandBuffer,
    VkBuffer dstBuffer,
    VkDeviceSize dstOffset,
    VkDeviceSize dataSize,
    const void* pData) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_update_buffer(dstBuffer, dstOffset, dataSize, pData);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdFillBuffer(
    VkCommandBuffer commandBuffer,
    VkBuffer dstBuffer,
    VkDeviceSize dstOffset,
    VkDeviceSize size,
    uint32_t data) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_fill_buffer(dstBuffer, dstOffset, size, data);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdClearColorImage(
    VkCommandBuffer commandBuffer,
    VkImage image,
    VkImageLayout imageLayout,
    const VkClearColorValue* pColor,
    uint32_t rangeCount,
    const VkImageSubresourceRange* pRanges) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_clear_color_image(image, imageLayout, pColor, rangeCount, pRanges);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdClearDepthStencilImage(
    VkCommandBuffer commandBuffer,
    VkImage image,
    VkImageLayout imageLayout,
    const VkClearDepthStencilValue* pDepthStencil,
    uint32_t rangeCount,
    const VkImageSubresourceRange* pRanges) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_clear_depth_stencil_image(image, imageLayout, pDepthStencil, rangeCount, pRanges);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdClearAttachments(
    VkCommandBuffer commandBuffer,
    uint32_t attachmentCount,
    const VkClearAttachment* pAttachments,
    uint32_t rectCount,
    const VkClearRect* pRects) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_clear_attachments(attachmentCount, pAttachments, rectCount, pRects);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdResolveImage(
    VkCommandBuffer commandBuffer,
    VkImage srcImage,
    VkImageLayout srcImageLayout,
    VkImage dstImage,
    VkImageLayout dstImageLayout,
    uint32_t regionCount,
    const VkImageResolve* pRegions) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_resolve_image(
        srcImage, srcImageLayout, dstImage, dstImageLayout, regionCount, pRegions);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdSetEvent(
    VkCommandBuffer commandBuffer,
    VkEvent event,
    VkPipelineStageFlags stageMask) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_set_event(event, stageMask);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdResetEvent(
    VkCommandBuffer commandBuffer,
    VkEvent event,
    VkPipelineStageFlags stageMask) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_reset_event(event, stageMask);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdWaitEvents(
    VkCommandBuffer commandBuffer,
    uint32_t eventCount,
    const VkEvent* pEvents,
    VkPipelineStageFlags srcStageMask,
    VkPipelineStageFlags dstStageMask,
    uint32_t memoryBarrierCount,
    const VkMemoryBarrier* pMemoryBarriers,
    uint32_t bufferMemoryBarrierCount,
    const VkBufferMemoryBarrier* pBufferMemoryBarriers,
    uint32_t imageMemoryBarrierCount,
    const VkImageMemoryBarrier* pImageMemoryBarriers) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_wait_events(
        eventCount, pEvents, srcStageMask, dstStageMask,
        memoryBarrierCount, pMemoryBarriers,
        bufferMemoryBarrierCount, pBufferMemoryBarriers,
        imageMemoryBarrierCount, pImageMemoryBarriers);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdPipelineBarrier(
    VkCommandBuffer commandBuffer,
    VkPipelineStageFlags srcStageMask,
    VkPipelineStageFlags dstStageMask,
    VkDependencyFlags dependencyFlags,
    uint32_t memoryBarrierCount,
    const VkMemoryBarrier* pMemoryBarriers,
    uint32_t bufferMemoryBarrierCount,
    const VkBufferMemoryBarrier* pBufferMemoryBarriers,
    uint32_t imageMemoryBarrierCount,
    const VkImageMemoryBarrier* pImageMemoryBarriers) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_pipeline_barrier(
        srcStageMask, dstStageMask, dependencyFlags,
        memoryBarrierCount, pMemoryBarriers,
        bufferMemoryBarrierCount, pBufferMemoryBarriers,
        imageMemoryBarrierCount, pImageMemoryBarriers);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdBeginQuery(
    VkCommandBuffer commandBuffer,
    VkQueryPool queryPool,
    uint32_t query,
    VkQueryControlFlags flags) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_begin_query(queryPool, query, flags);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdEndQuery(
    VkCommandBuffer commandBuffer,
    VkQueryPool queryPool,
    uint32_t query) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_end_query(queryPool, query);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdResetQueryPool(
    VkCommandBuffer commandBuffer,
    VkQueryPool queryPool,
    uint32_t firstQuery,
    uint32_t queryCount) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_reset_query_pool(queryPool, firstQuery, queryCount);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdWriteTimestamp(
    VkCommandBuffer commandBuffer,
    VkPipelineStageFlagBits pipelineStage,
    VkQueryPool queryPool,
    uint32_t query) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_write_timestamp(pipelineStage, queryPool, query);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdCopyQueryPoolResults(
    VkCommandBuffer commandBuffer,
    VkQueryPool queryPool,
    uint32_t firstQuery,
    uint32_t queryCount,
    VkBuffer dstBuffer,
    VkDeviceSize dstOffset,
    VkDeviceSize stride,
    VkQueryResultFlags flags) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_copy_query_pool_results(
        queryPool, firstQuery, queryCount, dstBuffer, dstOffset, stride, flags);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdPushConstants(
    VkCommandBuffer commandBuffer,
    VkPipelineLayout layout,
    VkShaderStageFlags stageFlags,
    uint32_t offset,
    uint32_t size,
    const void* pValues) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_push_constants(layout, stageFlags, offset, size, pValues);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdBeginRenderPass(
    VkCommandBuffer commandBuffer,
    const VkRenderPassBeginInfo* pRenderPassBegin,
    VkSubpassContents contents) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_begin_render_pass(pRenderPassBegin, contents);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdNextSubpass(
    VkCommandBuffer commandBuffer,
    VkSubpassContents contents) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_next_subpass(contents);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdEndRenderPass(VkCommandBuffer commandBuffer) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_end_render_pass();
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdExecuteCommands(
    VkCommandBuffer commandBuffer,
    uint32_t commandBufferCount,
    const VkCommandBuffer* pCommandBuffers) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_execute_commands(commandBufferCount, pCommandBuffers);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdSetDeviceMask(VkCommandBuffer commandBuffer, uint32_t deviceMask) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_set_device_mask(deviceMask);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdDispatchBase(
    VkCommandBuffer commandBuffer,
    uint32_t baseGroupX,
    uint32_t baseGroupY,
    uint32_t baseGroupZ,
    uint32_t groupCountX,
    uint32_t groupCountY,
    uint32_t groupCountZ) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_dispatch_base(
        baseGroupX, baseGroupY, baseGroupZ, groupCountX, groupCountY, groupCountZ);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdDrawIndirectCount(
    VkCommandBuffer commandBuffer,
    VkBuffer buffer,
    VkDeviceSize offset,
    VkBuffer countBuffer,
    VkDeviceSize countBufferOffset,
    uint32_t maxDrawCount,
    uint32_t stride) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_draw_indirect_count(buffer, offset, countBuffer, countBufferOffset, maxDrawCount, stride);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdDrawIndexedIndirectCount(
    VkCommandBuffer commandBuffer,
    VkBuffer buffer,
    VkDeviceSize offset,
    VkBuffer countBuffer,
    VkDeviceSize countBufferOffset,
    uint32_t maxDrawCount,
    uint32_t stride) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_draw_indexed_indirect_count(
        buffer, offset, countBuffer, countBufferOffset, maxDrawCount, stride);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdBeginRenderPass2(
    VkCommandBuffer commandBuffer,
    const VkRenderPassBeginInfo* pRenderPassBegin,
    const VkSubpassBeginInfo* pSubpassBeginInfo) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_begin_render_pass2(pRenderPassBegin, pSubpassBeginInfo);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdNextSubpass2(
    VkCommandBuffer commandBuffer,
    const VkSubpassBeginInfo* pSubpassBeginInfo,
    const VkSubpassEndInfo* pSubpassEndInfo) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_next_subpass2(pSubpassBeginInfo, pSubpassEndInfo);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdEndRenderPass2(
    VkCommandBuffer commandBuffer,
    const VkSubpassEndInfo* pSubpassEndInfo) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_end_render_pass2(pSubpassEndInfo);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdPipelineBarrier2(
    VkCommandBuffer commandBuffer,
    const VkDependencyInfo* pDependencyInfo) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_pipeline_barrier2(pDependencyInfo);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdSetEvent2(
    VkCommandBuffer commandBuffer,
    VkEvent event,
    const VkDependencyInfo* pDependencyInfo) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_set_event2(event, pDependencyInfo);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdResetEvent2(
    VkCommandBuffer commandBuffer,
    VkEvent event,
    VkPipelineStageFlags2 stageMask) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_reset_event2(event, stageMask);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdWaitEvents2(
    VkCommandBuffer commandBuffer,
    uint32_t eventCount,
    const VkEvent* pEvents,
    const VkDependencyInfo* pDependencyInfos) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_wait_events2(eventCount, pEvents, pDependencyInfos);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdWriteTimestamp2(
    VkCommandBuffer commandBuffer,
    VkPipelineStageFlags2 stage,
    VkQueryPool queryPool,
    uint32_t query) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_write_timestamp2(stage, queryPool, query);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdCopyBuffer2(
    VkCommandBuffer commandBuffer,
    const VkCopyBufferInfo2* pCopyBufferInfo) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_copy_buffer2(pCopyBufferInfo);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdCopyImage2(
    VkCommandBuffer commandBuffer,
    const VkCopyImageInfo2* pCopyImageInfo) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_copy_image2(pCopyImageInfo);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdCopyBufferToImage2(
    VkCommandBuffer commandBuffer,
    const VkCopyBufferToImageInfo2* pCopyBufferToImageInfo) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_copy_buffer_to_image2(pCopyBufferToImageInfo);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdCopyImageToBuffer2(
    VkCommandBuffer commandBuffer,
    const VkCopyImageToBufferInfo2* pCopyImageToBufferInfo) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_copy_image_to_buffer2(pCopyImageToBufferInfo);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdBlitImage2(
    VkCommandBuffer commandBuffer,
    const VkBlitImageInfo2* pBlitImageInfo) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_blit_image2(pBlitImageInfo);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdResolveImage2(
    VkCommandBuffer commandBuffer,
    const VkResolveImageInfo2* pResolveImageInfo) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_resolve_image2(pResolveImageInfo);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdBeginRendering(
    VkCommandBuffer commandBuffer,
    const VkRenderingInfo* pRenderingInfo) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_begin_rendering(pRenderingInfo);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdEndRendering(VkCommandBuffer commandBuffer) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_end_rendering();
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdSetCullMode(
    VkCommandBuffer commandBuffer,
    VkCullModeFlags cullMode) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_set_cull_mode(cullMode);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdSetFrontFace(
    VkCommandBuffer commandBuffer,
    VkFrontFace frontFace) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_set_front_face(frontFace);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdSetPrimitiveTopology(
    VkCommandBuffer commandBuffer,
    VkPrimitiveTopology primitiveTopology) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_set_primitive_topology(primitiveTopology);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdSetViewportWithCount(
    VkCommandBuffer commandBuffer,
    uint32_t viewportCount,
    const VkViewport* pViewports) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_set_viewport_with_count(viewportCount, pViewports);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdSetScissorWithCount(
    VkCommandBuffer commandBuffer,
    uint32_t scissorCount,
    const VkRect2D* pScissors) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_set_scissor_with_count(scissorCount, pScissors);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdBindVertexBuffers2(
    VkCommandBuffer commandBuffer,
    uint32_t firstBinding,
    uint32_t bindingCount,
    const VkBuffer* pBuffers,
    const VkDeviceSize* pOffsets,
    const VkDeviceSize* pSizes,
    const VkDeviceSize* pStrides) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_bind_vertex_buffers2(firstBinding, bindingCount, pBuffers, pOffsets, pSizes, pStrides);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdSetDepthTestEnable(
    VkCommandBuffer commandBuffer,
    VkBool32 depthTestEnable) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_set_depth_test_enable(depthTestEnable);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdSetDepthWriteEnable(
    VkCommandBuffer commandBuffer,
    VkBool32 depthWriteEnable) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_set_depth_write_enable(depthWriteEnable);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdSetDepthCompareOp(
    VkCommandBuffer commandBuffer,
    VkCompareOp depthCompareOp) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_set_depth_compare_op(depthCompareOp);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdSetDepthBoundsTestEnable(
    VkCommandBuffer commandBuffer,
    VkBool32 depthBoundsTestEnable) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_set_depth_bounds_test_enable(depthBoundsTestEnable);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdSetStencilTestEnable(
    VkCommandBuffer commandBuffer,
    VkBool32 stencilTestEnable) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_set_stencil_test_enable(stencilTestEnable);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdSetStencilOp(
    VkCommandBuffer commandBuffer,
    VkStencilFaceFlags faceMask,
    VkStencilOp failOp,
    VkStencilOp passOp,
    VkStencilOp depthFailOp,
    VkCompareOp compareOp) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_set_stencil_op(faceMask, failOp, passOp, depthFailOp, compareOp);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdSetRasterizerDiscardEnable(
    VkCommandBuffer commandBuffer,
    VkBool32 rasterizerDiscardEnable) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_set_rasterizer_discard_enable(rasterizerDiscardEnable);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdSetDepthBiasEnable(
    VkCommandBuffer commandBuffer,
    VkBool32 depthBiasEnable) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_set_depth_bias_enable(depthBiasEnable);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkCmdSetPrimitiveRestartEnable(
    VkCommandBuffer commandBuffer,
    VkBool32 primitiveRestartEnable) {
    QIV_CMD_REC(commandBuffer);
    rec.cmd_set_primitive_restart_enable(primitiveRestartEnable);
}

#undef QIV_CMD_REC

// =========================================================================
// VK_ANDROID_native_buffer WSI Entrypoints
// =========================================================================

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkGetSwapchainGrallocUsageANDROID(
    VkDevice /*device*/,
    VkFormat /*format*/,
    VkImageUsageFlags /*imageUsage*/,
    int* grallocUsage) {
    if (grallocUsage != nullptr) {
        *grallocUsage = static_cast<int>(QIV_GRALLOC_USAGE_GPU_RENDER_TARGET);
    }
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkGetSwapchainGrallocUsage2ANDROID(
    VkDevice /*device*/,
    VkFormat /*format*/,
    VkImageUsageFlags /*imageUsage*/,
    VkSwapchainImageUsageFlagsANDROID /*swapchainImageUsage*/,
    uint64_t* grallocConsumerUsage,
    uint64_t* grallocProducerUsage) {
    if (grallocConsumerUsage != nullptr) {
        *grallocConsumerUsage = QIV_GRALLOC_USAGE_GPU_TEXTURE;
    }
    if (grallocProducerUsage != nullptr) {
        *grallocProducerUsage = QIV_GRALLOC_USAGE_GPU_RENDER_TARGET;
    }
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkGetSwapchainGrallocUsage3ANDROID(
    VkDevice /*device*/,
    const VkGrallocUsageInfoANDROID* /*grallocUsageInfo*/,
    uint64_t* grallocUsage) {
    if (grallocUsage != nullptr) {
        *grallocUsage = QIV_GRALLOC_USAGE_GPU_RENDER_TARGET | QIV_GRALLOC_USAGE_GPU_TEXTURE;
    }
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkGetSwapchainGrallocUsage4ANDROID(
    VkDevice /*device*/,
    const VkGrallocUsageInfo2ANDROID* /*grallocUsageInfo*/,
    uint64_t* grallocUsage) {
    if (grallocUsage != nullptr) {
        *grallocUsage = QIV_GRALLOC_USAGE_GPU_RENDER_TARGET | QIV_GRALLOC_USAGE_GPU_TEXTURE;
    }
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkAcquireImageANDROID(
    VkDevice device,
    VkImage image,
    int nativeFenceFd,
    VkSemaphore semaphore,
    VkFence fence) {
    if (nativeFenceFd >= 0) {
        ::close(nativeFenceFd);
    }
    auto* dev = reinterpret_cast<QivVkDeviceObj*>(device);
    if (dev == nullptr || image == VK_NULL_HANDLE) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    return wire_status(
        dev,
        QIV_VK_OP_QIV_ACQUIRE_ANDROID_IMAGE,
        [image, semaphore, fence](qiv::gfx::VkWireWriter& w) {
            return w.write_pod<uint64_t>(to_wire_id(image)) &&
                   w.write_pod<uint64_t>(to_wire_id(semaphore)) &&
                   w.write_pod<uint64_t>(to_wire_id(fence));
        });
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkQueueSignalReleaseImageANDROID(
    VkQueue queue,
    uint32_t waitSemaphoreCount,
    const VkSemaphore* pWaitSemaphores,
    VkImage image,
    int* pNativeFenceFd) {
    if (pNativeFenceFd != nullptr) {
        *pNativeFenceFd = -1;
    }
    auto* q = reinterpret_cast<QivVkQueueObj*>(queue);
    if (q == nullptr || q->device == nullptr || image == VK_NULL_HANDLE ||
        (waitSemaphoreCount > 0u && pWaitSemaphores == nullptr)) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    std::vector<uint64_t> wait_sems;
    wait_sems.reserve(waitSemaphoreCount);
    for (uint32_t i = 0u; i < waitSemaphoreCount; ++i) {
        wait_sems.push_back(to_wire_id(pWaitSemaphores[i]));
    }
    return wire_status(
        q->device,
        QIV_VK_OP_QIV_SIGNAL_RELEASE_ANDROID_IMAGE,
        [image, &wait_sems](qiv::gfx::VkWireWriter& w) {
            return w.write_pod<uint64_t>(to_wire_id(image)) &&
                   w.write_array<uint64_t>(wait_sems);
        });
}

// =========================================================================
// Dispatch Tables (vkGetDeviceProcAddr / vkGetInstanceProcAddr)
// =========================================================================

#define QIV_VK_RET(fn) \
    if (std::strcmp(pName, #fn) == 0) return reinterpret_cast<PFN_vkVoidFunction>(qiv_##fn)
#define QIV_VK_ALIAS(ext_name, fn) \
    if (std::strcmp(pName, #ext_name) == 0) return reinterpret_cast<PFN_vkVoidFunction>(qiv_##fn)

PFN_vkVoidFunction lookup_device_proc(const char* pName) noexcept {
    if (pName == nullptr) {
        return nullptr;
    }
    QIV_VK_RET(vkDestroyDevice);
    QIV_VK_RET(vkGetDeviceQueue);
    QIV_VK_RET(vkGetDeviceQueue2);
    QIV_VK_RET(vkGetDeviceGroupPeerMemoryFeatures);
    QIV_VK_ALIAS(vkGetDeviceGroupPeerMemoryFeaturesKHR, vkGetDeviceGroupPeerMemoryFeatures);
    QIV_VK_RET(vkDeviceWaitIdle);
    QIV_VK_RET(vkQueueWaitIdle);
    QIV_VK_RET(vkQueueSubmit);
    QIV_VK_RET(vkQueueSubmit2);
    QIV_VK_ALIAS(vkQueueSubmit2KHR, vkQueueSubmit2);
    QIV_VK_RET(vkQueueBindSparse);

    // Memory
    QIV_VK_RET(vkAllocateMemory);
    QIV_VK_RET(vkFreeMemory);
    QIV_VK_RET(vkMapMemory);
    QIV_VK_RET(vkUnmapMemory);
    QIV_VK_RET(vkFlushMappedMemoryRanges);
    QIV_VK_RET(vkInvalidateMappedMemoryRanges);
    QIV_VK_RET(vkGetDeviceMemoryCommitment);

    // Buffers & Images
    QIV_VK_RET(vkCreateBuffer);
    QIV_VK_RET(vkDestroyBuffer);
    QIV_VK_RET(vkGetBufferMemoryRequirements);
    QIV_VK_RET(vkGetBufferMemoryRequirements2);
    QIV_VK_ALIAS(vkGetBufferMemoryRequirements2KHR, vkGetBufferMemoryRequirements2);
    QIV_VK_RET(vkGetDeviceBufferMemoryRequirements);
    QIV_VK_ALIAS(vkGetDeviceBufferMemoryRequirementsKHR, vkGetDeviceBufferMemoryRequirements);
    QIV_VK_RET(vkBindBufferMemory);
    QIV_VK_RET(vkBindBufferMemory2);
    QIV_VK_ALIAS(vkBindBufferMemory2KHR, vkBindBufferMemory2);
    QIV_VK_RET(vkCreateBufferView);
    QIV_VK_RET(vkDestroyBufferView);

    QIV_VK_RET(vkCreateImage);
    QIV_VK_RET(vkDestroyImage);
    QIV_VK_RET(vkGetImageMemoryRequirements);
    QIV_VK_RET(vkGetImageMemoryRequirements2);
    QIV_VK_ALIAS(vkGetImageMemoryRequirements2KHR, vkGetImageMemoryRequirements2);
    QIV_VK_RET(vkGetDeviceImageMemoryRequirements);
    QIV_VK_ALIAS(vkGetDeviceImageMemoryRequirementsKHR, vkGetDeviceImageMemoryRequirements);
    QIV_VK_RET(vkGetImageSparseMemoryRequirements);
    QIV_VK_RET(vkGetImageSparseMemoryRequirements2);
    QIV_VK_ALIAS(vkGetImageSparseMemoryRequirements2KHR, vkGetImageSparseMemoryRequirements2);
    QIV_VK_RET(vkGetDeviceImageSparseMemoryRequirements);
    QIV_VK_ALIAS(
        vkGetDeviceImageSparseMemoryRequirementsKHR, vkGetDeviceImageSparseMemoryRequirements);
    QIV_VK_RET(vkGetImageSubresourceLayout);
    QIV_VK_RET(vkBindImageMemory);
    QIV_VK_RET(vkBindImageMemory2);
    QIV_VK_ALIAS(vkBindImageMemory2KHR, vkBindImageMemory2);
    QIV_VK_RET(vkCreateImageView);
    QIV_VK_RET(vkDestroyImageView);
    QIV_VK_RET(vkCreateSampler);
    QIV_VK_RET(vkDestroySampler);

    // Sync & Queries
    QIV_VK_RET(vkCreateFence);
    QIV_VK_RET(vkDestroyFence);
    QIV_VK_RET(vkResetFences);
    QIV_VK_RET(vkGetFenceStatus);
    QIV_VK_RET(vkWaitForFences);
    QIV_VK_RET(vkCreateSemaphore);
    QIV_VK_RET(vkDestroySemaphore);
    QIV_VK_RET(vkGetSemaphoreCounterValue);
    QIV_VK_ALIAS(vkGetSemaphoreCounterValueKHR, vkGetSemaphoreCounterValue);
    QIV_VK_RET(vkWaitSemaphores);
    QIV_VK_ALIAS(vkWaitSemaphoresKHR, vkWaitSemaphores);
    QIV_VK_RET(vkSignalSemaphore);
    QIV_VK_ALIAS(vkSignalSemaphoreKHR, vkSignalSemaphore);
    QIV_VK_RET(vkCreateEvent);
    QIV_VK_RET(vkDestroyEvent);
    QIV_VK_RET(vkGetEventStatus);
    QIV_VK_RET(vkSetEvent);
    QIV_VK_RET(vkResetEvent);
    QIV_VK_RET(vkCreateQueryPool);
    QIV_VK_RET(vkDestroyQueryPool);
    QIV_VK_RET(vkGetQueryPoolResults);
    QIV_VK_RET(vkResetQueryPool);
    QIV_VK_ALIAS(vkResetQueryPoolEXT, vkResetQueryPool);

    // Shaders, PipelineCache, Descriptors, RenderPasses, Framebuffers, Pipelines, PrivateData
    QIV_VK_RET(vkCreateShaderModule);
    QIV_VK_RET(vkDestroyShaderModule);
    QIV_VK_RET(vkCreatePipelineCache);
    QIV_VK_RET(vkDestroyPipelineCache);
    QIV_VK_RET(vkGetPipelineCacheData);
    QIV_VK_RET(vkMergePipelineCaches);
    QIV_VK_RET(vkCreateDescriptorSetLayout);
    QIV_VK_RET(vkDestroyDescriptorSetLayout);
    QIV_VK_RET(vkGetDescriptorSetLayoutSupport);
    QIV_VK_ALIAS(vkGetDescriptorSetLayoutSupportKHR, vkGetDescriptorSetLayoutSupport);
    QIV_VK_RET(vkCreatePipelineLayout);
    QIV_VK_RET(vkDestroyPipelineLayout);
    QIV_VK_RET(vkCreateDescriptorPool);
    QIV_VK_RET(vkDestroyDescriptorPool);
    QIV_VK_RET(vkResetDescriptorPool);
    QIV_VK_RET(vkAllocateDescriptorSets);
    QIV_VK_RET(vkFreeDescriptorSets);
    QIV_VK_RET(vkUpdateDescriptorSets);
    QIV_VK_RET(vkCreateDescriptorUpdateTemplate);
    QIV_VK_ALIAS(vkCreateDescriptorUpdateTemplateKHR, vkCreateDescriptorUpdateTemplate);
    QIV_VK_RET(vkDestroyDescriptorUpdateTemplate);
    QIV_VK_ALIAS(vkDestroyDescriptorUpdateTemplateKHR, vkDestroyDescriptorUpdateTemplate);
    QIV_VK_RET(vkUpdateDescriptorSetWithTemplate);
    QIV_VK_ALIAS(vkUpdateDescriptorSetWithTemplateKHR, vkUpdateDescriptorSetWithTemplate);
    QIV_VK_RET(vkCreateRenderPass);
    QIV_VK_RET(vkCreateRenderPass2);
    QIV_VK_ALIAS(vkCreateRenderPass2KHR, vkCreateRenderPass2);
    QIV_VK_RET(vkDestroyRenderPass);
    QIV_VK_RET(vkGetRenderAreaGranularity);
    QIV_VK_RET(vkCreateFramebuffer);
    QIV_VK_RET(vkDestroyFramebuffer);
    QIV_VK_RET(vkCreateComputePipelines);
    QIV_VK_RET(vkCreateGraphicsPipelines);
    QIV_VK_RET(vkDestroyPipeline);
    QIV_VK_RET(vkCreatePrivateDataSlot);
    QIV_VK_ALIAS(vkCreatePrivateDataSlotEXT, vkCreatePrivateDataSlot);
    QIV_VK_RET(vkDestroyPrivateDataSlot);
    QIV_VK_ALIAS(vkDestroyPrivateDataSlotEXT, vkDestroyPrivateDataSlot);
    QIV_VK_RET(vkSetPrivateData);
    QIV_VK_ALIAS(vkSetPrivateDataEXT, vkSetPrivateData);
    QIV_VK_RET(vkGetPrivateData);
    QIV_VK_ALIAS(vkGetPrivateDataEXT, vkGetPrivateData);

    // Command Pools & Buffers
    QIV_VK_RET(vkCreateCommandPool);
    QIV_VK_RET(vkDestroyCommandPool);
    QIV_VK_RET(vkResetCommandPool);
    QIV_VK_RET(vkTrimCommandPool);
    QIV_VK_ALIAS(vkTrimCommandPoolKHR, vkTrimCommandPool);
    QIV_VK_RET(vkAllocateCommandBuffers);
    QIV_VK_RET(vkFreeCommandBuffers);
    QIV_VK_RET(vkBeginCommandBuffer);
    QIV_VK_RET(vkEndCommandBuffer);
    QIV_VK_RET(vkResetCommandBuffer);

    // vkCmd* 1.0
    QIV_VK_RET(vkCmdBindPipeline);
    QIV_VK_RET(vkCmdSetViewport);
    QIV_VK_RET(vkCmdSetScissor);
    QIV_VK_RET(vkCmdSetLineWidth);
    QIV_VK_RET(vkCmdSetDepthBias);
    QIV_VK_RET(vkCmdSetBlendConstants);
    QIV_VK_RET(vkCmdSetDepthBounds);
    QIV_VK_RET(vkCmdSetStencilCompareMask);
    QIV_VK_RET(vkCmdSetStencilWriteMask);
    QIV_VK_RET(vkCmdSetStencilReference);
    QIV_VK_RET(vkCmdBindDescriptorSets);
    QIV_VK_RET(vkCmdBindIndexBuffer);
    QIV_VK_RET(vkCmdBindVertexBuffers);
    QIV_VK_RET(vkCmdDraw);
    QIV_VK_RET(vkCmdDrawIndexed);
    QIV_VK_RET(vkCmdDrawIndirect);
    QIV_VK_RET(vkCmdDrawIndexedIndirect);
    QIV_VK_RET(vkCmdDispatch);
    QIV_VK_RET(vkCmdDispatchIndirect);
    QIV_VK_RET(vkCmdCopyBuffer);
    QIV_VK_RET(vkCmdCopyImage);
    QIV_VK_RET(vkCmdBlitImage);
    QIV_VK_RET(vkCmdCopyBufferToImage);
    QIV_VK_RET(vkCmdCopyImageToBuffer);
    QIV_VK_RET(vkCmdUpdateBuffer);
    QIV_VK_RET(vkCmdFillBuffer);
    QIV_VK_RET(vkCmdClearColorImage);
    QIV_VK_RET(vkCmdClearDepthStencilImage);
    QIV_VK_RET(vkCmdClearAttachments);
    QIV_VK_RET(vkCmdResolveImage);
    QIV_VK_RET(vkCmdSetEvent);
    QIV_VK_RET(vkCmdResetEvent);
    QIV_VK_RET(vkCmdWaitEvents);
    QIV_VK_RET(vkCmdPipelineBarrier);
    QIV_VK_RET(vkCmdBeginQuery);
    QIV_VK_RET(vkCmdEndQuery);
    QIV_VK_RET(vkCmdResetQueryPool);
    QIV_VK_RET(vkCmdWriteTimestamp);
    QIV_VK_RET(vkCmdCopyQueryPoolResults);
    QIV_VK_RET(vkCmdPushConstants);
    QIV_VK_RET(vkCmdBeginRenderPass);
    QIV_VK_RET(vkCmdNextSubpass);
    QIV_VK_RET(vkCmdEndRenderPass);
    QIV_VK_RET(vkCmdExecuteCommands);

    // vkCmd* 1.1 / 1.2 / 1.3 + KHR/EXT aliases
    QIV_VK_RET(vkCmdSetDeviceMask);
    QIV_VK_ALIAS(vkCmdSetDeviceMaskKHR, vkCmdSetDeviceMask);
    QIV_VK_RET(vkCmdDispatchBase);
    QIV_VK_ALIAS(vkCmdDispatchBaseKHR, vkCmdDispatchBase);
    QIV_VK_RET(vkCmdDrawIndirectCount);
    QIV_VK_ALIAS(vkCmdDrawIndirectCountKHR, vkCmdDrawIndirectCount);
    QIV_VK_RET(vkCmdDrawIndexedIndirectCount);
    QIV_VK_ALIAS(vkCmdDrawIndexedIndirectCountKHR, vkCmdDrawIndexedIndirectCount);
    QIV_VK_RET(vkCmdBeginRenderPass2);
    QIV_VK_ALIAS(vkCmdBeginRenderPass2KHR, vkCmdBeginRenderPass2);
    QIV_VK_RET(vkCmdNextSubpass2);
    QIV_VK_ALIAS(vkCmdNextSubpass2KHR, vkCmdNextSubpass2);
    QIV_VK_RET(vkCmdEndRenderPass2);
    QIV_VK_ALIAS(vkCmdEndRenderPass2KHR, vkCmdEndRenderPass2);
    QIV_VK_RET(vkCmdPipelineBarrier2);
    QIV_VK_ALIAS(vkCmdPipelineBarrier2KHR, vkCmdPipelineBarrier2);
    QIV_VK_RET(vkCmdSetEvent2);
    QIV_VK_ALIAS(vkCmdSetEvent2KHR, vkCmdSetEvent2);
    QIV_VK_RET(vkCmdResetEvent2);
    QIV_VK_ALIAS(vkCmdResetEvent2KHR, vkCmdResetEvent2);
    QIV_VK_RET(vkCmdWaitEvents2);
    QIV_VK_ALIAS(vkCmdWaitEvents2KHR, vkCmdWaitEvents2);
    QIV_VK_RET(vkCmdWriteTimestamp2);
    QIV_VK_ALIAS(vkCmdWriteTimestamp2KHR, vkCmdWriteTimestamp2);
    QIV_VK_RET(vkCmdCopyBuffer2);
    QIV_VK_ALIAS(vkCmdCopyBuffer2KHR, vkCmdCopyBuffer2);
    QIV_VK_RET(vkCmdCopyImage2);
    QIV_VK_ALIAS(vkCmdCopyImage2KHR, vkCmdCopyImage2);
    QIV_VK_RET(vkCmdCopyBufferToImage2);
    QIV_VK_ALIAS(vkCmdCopyBufferToImage2KHR, vkCmdCopyBufferToImage2);
    QIV_VK_RET(vkCmdCopyImageToBuffer2);
    QIV_VK_ALIAS(vkCmdCopyImageToBuffer2KHR, vkCmdCopyImageToBuffer2);
    QIV_VK_RET(vkCmdBlitImage2);
    QIV_VK_ALIAS(vkCmdBlitImage2KHR, vkCmdBlitImage2);
    QIV_VK_RET(vkCmdResolveImage2);
    QIV_VK_ALIAS(vkCmdResolveImage2KHR, vkCmdResolveImage2);
    QIV_VK_RET(vkCmdBeginRendering);
    QIV_VK_ALIAS(vkCmdBeginRenderingKHR, vkCmdBeginRendering);
    QIV_VK_RET(vkCmdEndRendering);
    QIV_VK_ALIAS(vkCmdEndRenderingKHR, vkCmdEndRendering);
    QIV_VK_RET(vkCmdSetCullMode);
    QIV_VK_ALIAS(vkCmdSetCullModeEXT, vkCmdSetCullMode);
    QIV_VK_RET(vkCmdSetFrontFace);
    QIV_VK_ALIAS(vkCmdSetFrontFaceEXT, vkCmdSetFrontFace);
    QIV_VK_RET(vkCmdSetPrimitiveTopology);
    QIV_VK_ALIAS(vkCmdSetPrimitiveTopologyEXT, vkCmdSetPrimitiveTopology);
    QIV_VK_RET(vkCmdSetViewportWithCount);
    QIV_VK_ALIAS(vkCmdSetViewportWithCountEXT, vkCmdSetViewportWithCount);
    QIV_VK_RET(vkCmdSetScissorWithCount);
    QIV_VK_ALIAS(vkCmdSetScissorWithCountEXT, vkCmdSetScissorWithCount);
    QIV_VK_RET(vkCmdBindVertexBuffers2);
    QIV_VK_ALIAS(vkCmdBindVertexBuffers2EXT, vkCmdBindVertexBuffers2);
    QIV_VK_RET(vkCmdSetDepthTestEnable);
    QIV_VK_ALIAS(vkCmdSetDepthTestEnableEXT, vkCmdSetDepthTestEnable);
    QIV_VK_RET(vkCmdSetDepthWriteEnable);
    QIV_VK_ALIAS(vkCmdSetDepthWriteEnableEXT, vkCmdSetDepthWriteEnable);
    QIV_VK_RET(vkCmdSetDepthCompareOp);
    QIV_VK_ALIAS(vkCmdSetDepthCompareOpEXT, vkCmdSetDepthCompareOp);
    QIV_VK_RET(vkCmdSetDepthBoundsTestEnable);
    QIV_VK_ALIAS(vkCmdSetDepthBoundsTestEnableEXT, vkCmdSetDepthBoundsTestEnable);
    QIV_VK_RET(vkCmdSetStencilTestEnable);
    QIV_VK_ALIAS(vkCmdSetStencilTestEnableEXT, vkCmdSetStencilTestEnable);
    QIV_VK_RET(vkCmdSetStencilOp);
    QIV_VK_ALIAS(vkCmdSetStencilOpEXT, vkCmdSetStencilOp);
    QIV_VK_RET(vkCmdSetRasterizerDiscardEnable);
    QIV_VK_ALIAS(vkCmdSetRasterizerDiscardEnableEXT, vkCmdSetRasterizerDiscardEnable);
    QIV_VK_RET(vkCmdSetDepthBiasEnable);
    QIV_VK_ALIAS(vkCmdSetDepthBiasEnableEXT, vkCmdSetDepthBiasEnable);
    QIV_VK_RET(vkCmdSetPrimitiveRestartEnable);
    QIV_VK_ALIAS(vkCmdSetPrimitiveRestartEnableEXT, vkCmdSetPrimitiveRestartEnable);

    // VK_ANDROID_native_buffer
    QIV_VK_RET(vkGetSwapchainGrallocUsageANDROID);
    QIV_VK_RET(vkGetSwapchainGrallocUsage2ANDROID);
    QIV_VK_RET(vkGetSwapchainGrallocUsage3ANDROID);
    QIV_VK_RET(vkGetSwapchainGrallocUsage4ANDROID);
    QIV_VK_RET(vkAcquireImageANDROID);
    QIV_VK_RET(vkQueueSignalReleaseImageANDROID);

    return nullptr;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL qiv_vkGetDeviceProcAddr(
    VkDevice /*device*/,
    const char* pName) {
    if (pName == nullptr) {
        return nullptr;
    }
    QIV_VK_RET(vkGetDeviceProcAddr);
    return lookup_device_proc(pName);
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL qiv_vkGetInstanceProcAddr(
    VkInstance instance,
    const char* pName) {
    if (pName == nullptr) {
        return nullptr;
    }
    QIV_VK_RET(vkGetInstanceProcAddr);
    QIV_VK_RET(vkEnumerateInstanceVersion);
    QIV_VK_RET(vkEnumerateInstanceExtensionProperties);
    QIV_VK_RET(vkEnumerateInstanceLayerProperties);
    QIV_VK_RET(vkCreateInstance);

    if (instance == VK_NULL_HANDLE) {
        return nullptr;
    }

    QIV_VK_RET(vkDestroyInstance);
    QIV_VK_RET(vkEnumeratePhysicalDevices);
    QIV_VK_RET(vkEnumeratePhysicalDeviceGroups);
    QIV_VK_ALIAS(vkEnumeratePhysicalDeviceGroupsKHR, vkEnumeratePhysicalDeviceGroups);
    QIV_VK_RET(vkGetPhysicalDeviceProperties);
    QIV_VK_RET(vkGetPhysicalDeviceProperties2);
    QIV_VK_ALIAS(vkGetPhysicalDeviceProperties2KHR, vkGetPhysicalDeviceProperties2);
    QIV_VK_RET(vkGetPhysicalDeviceFeatures);
    QIV_VK_RET(vkGetPhysicalDeviceFeatures2);
    QIV_VK_ALIAS(vkGetPhysicalDeviceFeatures2KHR, vkGetPhysicalDeviceFeatures2);
    QIV_VK_RET(vkGetPhysicalDeviceQueueFamilyProperties);
    QIV_VK_RET(vkGetPhysicalDeviceQueueFamilyProperties2);
    QIV_VK_ALIAS(vkGetPhysicalDeviceQueueFamilyProperties2KHR, vkGetPhysicalDeviceQueueFamilyProperties2);
    QIV_VK_RET(vkGetPhysicalDeviceMemoryProperties);
    QIV_VK_RET(vkGetPhysicalDeviceMemoryProperties2);
    QIV_VK_ALIAS(vkGetPhysicalDeviceMemoryProperties2KHR, vkGetPhysicalDeviceMemoryProperties2);
    QIV_VK_RET(vkEnumerateDeviceExtensionProperties);
    QIV_VK_RET(vkEnumerateDeviceLayerProperties);
    QIV_VK_RET(vkGetPhysicalDeviceFormatProperties);
    QIV_VK_RET(vkGetPhysicalDeviceFormatProperties2);
    QIV_VK_ALIAS(vkGetPhysicalDeviceFormatProperties2KHR, vkGetPhysicalDeviceFormatProperties2);
    QIV_VK_RET(vkGetPhysicalDeviceImageFormatProperties);
    QIV_VK_RET(vkGetPhysicalDeviceImageFormatProperties2);
    QIV_VK_ALIAS(
        vkGetPhysicalDeviceImageFormatProperties2KHR, vkGetPhysicalDeviceImageFormatProperties2);
    QIV_VK_RET(vkGetPhysicalDeviceSparseImageFormatProperties);
    QIV_VK_RET(vkGetPhysicalDeviceSparseImageFormatProperties2);
    QIV_VK_ALIAS(
        vkGetPhysicalDeviceSparseImageFormatProperties2KHR,
        vkGetPhysicalDeviceSparseImageFormatProperties2);
    QIV_VK_RET(vkGetPhysicalDeviceExternalBufferProperties);
    QIV_VK_ALIAS(
        vkGetPhysicalDeviceExternalBufferPropertiesKHR, vkGetPhysicalDeviceExternalBufferProperties);
    QIV_VK_RET(vkGetPhysicalDeviceExternalSemaphoreProperties);
    QIV_VK_ALIAS(
        vkGetPhysicalDeviceExternalSemaphorePropertiesKHR,
        vkGetPhysicalDeviceExternalSemaphoreProperties);
    QIV_VK_RET(vkGetPhysicalDeviceExternalFenceProperties);
    QIV_VK_ALIAS(
        vkGetPhysicalDeviceExternalFencePropertiesKHR, vkGetPhysicalDeviceExternalFenceProperties);
    QIV_VK_RET(vkGetPhysicalDeviceToolProperties);
    QIV_VK_ALIAS(vkGetPhysicalDeviceToolPropertiesEXT, vkGetPhysicalDeviceToolProperties);
    QIV_VK_RET(vkCreateDevice);
    QIV_VK_RET(vkGetDeviceProcAddr);
    return lookup_device_proc(pName);
}

#undef QIV_VK_ALIAS
#undef QIV_VK_RET

int qiv_hwvulkan_close(hw_device_t* device) {
    delete reinterpret_cast<hwvulkan_device_t*>(device);
    return 0;
}

int qiv_hwvulkan_open(
    const hw_module_t* module,
    const char* id,
    hw_device_t** device) {
    if (id == nullptr || std::strcmp(id, HWVULKAN_DEVICE_0) != 0 || device == nullptr) {
        return -EINVAL;
    }
    auto* hal_dev = new (std::nothrow) hwvulkan_device_t{};
    if (hal_dev == nullptr) {
        return -ENOMEM;
    }
    hal_dev->common.tag = HARDWARE_DEVICE_TAG;
    hal_dev->common.version = HWVULKAN_DEVICE_API_VERSION_0_1;
    hal_dev->common.module = const_cast<hw_module_t*>(module);
    hal_dev->common.close = qiv_hwvulkan_close;
    hal_dev->EnumerateInstanceExtensionProperties = qiv_vkEnumerateInstanceExtensionProperties;
    hal_dev->CreateInstance = qiv_vkCreateInstance;
    hal_dev->GetInstanceProcAddr = qiv_vkGetInstanceProcAddr;
    *device = &hal_dev->common;
    return 0;
}

hw_module_methods_t g_qiv_vk_module_methods = {
    .open = qiv_hwvulkan_open,
};

} // namespace

extern "C" {

QIV_VK_EXPORT hwvulkan_module_t HAL_MODULE_INFO_SYM = {
    .common = {
        .tag = HARDWARE_MODULE_TAG,
        .module_api_version = HWVULKAN_MODULE_API_VERSION_0_1,
        .hal_api_version = HARDWARE_HAL_API_VERSION,
        .id = HWVULKAN_HARDWARE_MODULE_ID,
        .name = "QivPlayer Paravirtual Vulkan 1.3 ICD",
        .author = "QivPlayer",
        .methods = &g_qiv_vk_module_methods,
        .dso = nullptr,
        .reserved = {},
    },
};

QIV_VK_EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vk_icdGetInstanceProcAddr(
    VkInstance instance,
    const char* pName) {
    return qiv_vkGetInstanceProcAddr(instance, pName);
}

QIV_VK_EXPORT VKAPI_ATTR VkResult VKAPI_CALL vk_icdNegotiateLoaderICDInterfaceVersion(
    uint32_t* pSupportedVersion) {
    if (pSupportedVersion == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (*pSupportedVersion > 5u) {
        *pSupportedVersion = 5u;
    }
    return VK_SUCCESS;
}

} // extern "C"

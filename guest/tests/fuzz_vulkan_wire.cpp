// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Linux libFuzzer + ASan/UBSan harness for QivPlayer's production Vulkan 1.3 host decoder
// (VulkanWireDecoder + VulkanResourceTable + vulkan_cmd_replay + SPIRV-Tools validator).
// Enforces zero UAF, zero double-destroy, zero premature memory/parent free, zero OOB
// memory upload/download, and zero handle/quota leaks across arbitrary untrusted wire packets.

#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include <vulkan/vulkan.h>

#include "gfx/vulkan_cmd_replay.hpp"
#include "gfx/vulkan_resource_table.hpp"
#include "gfx/vulkan_wire_decoder.hpp"
#include "vk_qiv_opcodes.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

[[noreturn]] void fuzz_invariant_fail(const char* msg) noexcept {
    std::fprintf(stderr, "[fuzz_vulkan_wire] INVARIANT VIOLATION: %s\n", msg);
    std::abort();
}

#define FUZZ_ASSERT(cond, msg)        \
    do {                              \
        if (!(cond)) {                \
            fuzz_invariant_fail(msg); \
        }                             \
    } while (0)

template <typename H>
uint64_t h2u(H h) noexcept {
    return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(h));
}

template <typename H>
H u2h(uint64_t v) noexcept {
    return reinterpret_cast<H>(static_cast<uintptr_t>(v));
}

struct MockMemObj {
    uint64_t size = 0ULL;
    std::vector<uint8_t> backing;
    bool mapped = false;
    uint32_t bound_children = 0u;
};

struct MockBufObj {
    uint64_t size = 0ULL;
    uint64_t bound_mem = 0ULL;
    uint32_t view_refs = 0u;
};

struct MockImgObj {
    uint64_t bound_mem = 0ULL;
    uint32_t view_refs = 0u;
};

struct MockImgViewObj {
    uint64_t image = 0ULL;
    uint32_t fb_refs = 0u;
};

struct MockFbObj {
    std::vector<uint64_t> views;
};

struct StatefulMockDriver {
    uint64_t next_id = 0x1000ULL;

    std::unordered_map<uint64_t, MockMemObj> memories;
    std::unordered_map<uint64_t, MockBufObj> buffers;
    std::unordered_map<uint64_t, uint64_t> buffer_views; // bv -> buf
    std::unordered_map<uint64_t, MockImgObj> images;
    std::unordered_map<uint64_t, MockImgViewObj> image_views;
    std::unordered_map<uint64_t, MockFbObj> framebuffers;
    std::unordered_set<uint64_t> samplers;
    std::unordered_set<uint64_t> shaders;
    std::unordered_set<uint64_t> dsls;
    std::unordered_set<uint64_t> pipe_layouts;
    std::unordered_set<uint64_t> desc_pools;
    std::unordered_map<uint64_t, uint64_t> desc_sets; // ds -> pool
    std::unordered_set<uint64_t> templates;
    std::unordered_set<uint64_t> render_passes;
    std::unordered_set<uint64_t> pipelines;
    std::unordered_set<uint64_t> cmd_pools;
    std::unordered_map<uint64_t, uint64_t> cmd_bufs; // cb -> pool
    std::unordered_set<uint64_t> fences;
    std::unordered_set<uint64_t> semaphores;
    std::unordered_set<uint64_t> events;
    std::unordered_set<uint64_t> query_pools;

    uint64_t alloc_id() noexcept { return next_id++; }

    [[nodiscard]] bool all_empty() const noexcept {
        return memories.empty() && buffers.empty() && buffer_views.empty() && images.empty() &&
               image_views.empty() && framebuffers.empty() && samplers.empty() && shaders.empty() &&
               dsls.empty() && pipe_layouts.empty() && desc_pools.empty() && desc_sets.empty() &&
               templates.empty() && render_passes.empty() && pipelines.empty() && cmd_pools.empty() &&
               cmd_bufs.empty() && fences.empty() && semaphores.empty() && events.empty() &&
               query_pools.empty();
    }
};

StatefulMockDriver* g_drv = nullptr;

// --- Memory ---
VKAPI_ATTR VkResult VKAPI_CALL m_alloc_mem(
    VkDevice, const VkMemoryAllocateInfo* info, const VkAllocationCallbacks*, VkDeviceMemory* out) {
    if (info == nullptr || info->allocationSize == 0ULL || info->allocationSize > (4ULL << 20)) {
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    const uint64_t id = g_drv->alloc_id();
    MockMemObj obj{};
    obj.size = info->allocationSize;
    obj.backing.resize(static_cast<size_t>(info->allocationSize), 0u);
    g_drv->memories.emplace(id, std::move(obj));
    *out = u2h<VkDeviceMemory>(id);
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL m_free_mem(VkDevice, VkDeviceMemory mem, const VkAllocationCallbacks*) {
    if (mem == VK_NULL_HANDLE) {
        return;
    }
    const uint64_t id = h2u(mem);
    auto it = g_drv->memories.find(id);
    FUZZ_ASSERT(it != g_drv->memories.end(), "double-free or unknown VkDeviceMemory");
    FUZZ_ASSERT(it->second.bound_children == 0u, "vkFreeMemory while buffer/image still bound");
    g_drv->memories.erase(it);
}

VKAPI_ATTR VkResult VKAPI_CALL m_map_mem(
    VkDevice, VkDeviceMemory mem, VkDeviceSize offset, VkDeviceSize size, VkMemoryMapFlags, void** out) {
    auto it = g_drv->memories.find(h2u(mem));
    FUZZ_ASSERT(it != g_drv->memories.end(), "vkMapMemory on unknown VkDeviceMemory");
    FUZZ_ASSERT(offset <= it->second.size, "vkMapMemory offset OOB");
    const uint64_t req = (size == VK_WHOLE_SIZE) ? (it->second.size - offset) : size;
    FUZZ_ASSERT(req <= it->second.size - offset, "vkMapMemory range OOB");
    it->second.mapped = true;
    *out = it->second.backing.data() + offset;
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL m_unmap_mem(VkDevice, VkDeviceMemory mem) {
    auto it = g_drv->memories.find(h2u(mem));
    FUZZ_ASSERT(it != g_drv->memories.end(), "vkUnmapMemory on unknown VkDeviceMemory");
    it->second.mapped = false;
}

VKAPI_ATTR VkResult VKAPI_CALL m_flush_ranges(VkDevice, uint32_t n, const VkMappedMemoryRange* r) {
    for (uint32_t i = 0u; i < n; ++i) {
        FUZZ_ASSERT(g_drv->memories.contains(h2u(r[i].memory)), "vkFlushMappedMemoryRanges unknown memory");
    }
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL m_inval_ranges(VkDevice, uint32_t n, const VkMappedMemoryRange* r) {
    for (uint32_t i = 0u; i < n; ++i) {
        FUZZ_ASSERT(g_drv->memories.contains(h2u(r[i].memory)), "vkInvalidateMappedMemoryRanges unknown memory");
    }
    return VK_SUCCESS;
}

// --- Buffer & BufferView ---
VKAPI_ATTR VkResult VKAPI_CALL m_create_buf(
    VkDevice, const VkBufferCreateInfo* ci, const VkAllocationCallbacks*, VkBuffer* out) {
    if (ci == nullptr || ci->size == 0ULL || ci->size > (4ULL << 20)) {
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    const uint64_t id = g_drv->alloc_id();
    g_drv->buffers.emplace(id, MockBufObj{ci->size, 0ULL, 0u});
    *out = u2h<VkBuffer>(id);
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL m_destroy_buf(VkDevice, VkBuffer buf, const VkAllocationCallbacks*) {
    if (buf == VK_NULL_HANDLE) {
        return;
    }
    const uint64_t id = h2u(buf);
    auto it = g_drv->buffers.find(id);
    FUZZ_ASSERT(it != g_drv->buffers.end(), "double-destroy or unknown VkBuffer");
    FUZZ_ASSERT(it->second.view_refs == 0u, "vkDestroyBuffer while VkBufferView still alive");
    if (it->second.bound_mem != 0ULL) {
        auto mit = g_drv->memories.find(it->second.bound_mem);
        FUZZ_ASSERT(mit != g_drv->memories.end() && mit->second.bound_children > 0u,
                    "bound memory vanished before VkBuffer");
        --mit->second.bound_children;
    }
    g_drv->buffers.erase(it);
}

VKAPI_ATTR void VKAPI_CALL m_get_buf_req(VkDevice, VkBuffer buf, VkMemoryRequirements* req) {
    auto it = g_drv->buffers.find(h2u(buf));
    FUZZ_ASSERT(it != g_drv->buffers.end(), "vkGetBufferMemoryRequirements on unknown VkBuffer");
    req->size = (it->second.size + 255ULL) & ~255ULL;
    req->alignment = 256ULL;
    req->memoryTypeBits = 0x3u;
}

VKAPI_ATTR VkResult VKAPI_CALL m_bind_buf(VkDevice, VkBuffer buf, VkDeviceMemory mem, VkDeviceSize off) {
    auto bit = g_drv->buffers.find(h2u(buf));
    auto mit = g_drv->memories.find(h2u(mem));
    FUZZ_ASSERT(bit != g_drv->buffers.end(), "vkBindBufferMemory unknown VkBuffer");
    FUZZ_ASSERT(mit != g_drv->memories.end(), "vkBindBufferMemory unknown VkDeviceMemory");
    FUZZ_ASSERT(bit->second.bound_mem == 0ULL, "double-bind VkBuffer");
    const uint64_t req_size = (bit->second.size + 255ULL) & ~255ULL;
    FUZZ_ASSERT((off % 256ULL) == 0ULL, "misaligned vkBindBufferMemory");
    FUZZ_ASSERT(off <= mit->second.size && req_size <= mit->second.size - off, "OOB vkBindBufferMemory");
    bit->second.bound_mem = mit->first;
    ++mit->second.bound_children;
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL m_create_bv(
    VkDevice, const VkBufferViewCreateInfo* ci, const VkAllocationCallbacks*, VkBufferView* out) {
    auto bit = g_drv->buffers.find(h2u(ci->buffer));
    FUZZ_ASSERT(bit != g_drv->buffers.end(), "vkCreateBufferView unknown VkBuffer");
    const uint64_t id = g_drv->alloc_id();
    g_drv->buffer_views.emplace(id, bit->first);
    ++bit->second.view_refs;
    *out = u2h<VkBufferView>(id);
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL m_destroy_bv(VkDevice, VkBufferView bv, const VkAllocationCallbacks*) {
    if (bv == VK_NULL_HANDLE) {
        return;
    }
    auto it = g_drv->buffer_views.find(h2u(bv));
    FUZZ_ASSERT(it != g_drv->buffer_views.end(), "double-destroy or unknown VkBufferView");
    auto bit = g_drv->buffers.find(it->second);
    FUZZ_ASSERT(bit != g_drv->buffers.end() && bit->second.view_refs > 0u, "buffer vanished before VkBufferView");
    --bit->second.view_refs;
    g_drv->buffer_views.erase(it);
}

// --- Image & ImageView ---
VKAPI_ATTR VkResult VKAPI_CALL m_create_img(
    VkDevice, const VkImageCreateInfo* ci, const VkAllocationCallbacks*, VkImage* out) {
    if (ci == nullptr || ci->extent.width == 0u || ci->extent.height == 0u || ci->extent.depth == 0u ||
        ci->extent.width > 4096u || ci->extent.height > 4096u || ci->extent.depth > 64u ||
        ci->mipLevels == 0u || ci->arrayLayers == 0u) {
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    const uint64_t id = g_drv->alloc_id();
    g_drv->images.emplace(id, MockImgObj{0ULL, 0u});
    *out = u2h<VkImage>(id);
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL m_destroy_img(VkDevice, VkImage img, const VkAllocationCallbacks*) {
    if (img == VK_NULL_HANDLE) {
        return;
    }
    auto it = g_drv->images.find(h2u(img));
    FUZZ_ASSERT(it != g_drv->images.end(), "double-destroy or unknown VkImage");
    FUZZ_ASSERT(it->second.view_refs == 0u, "vkDestroyImage while VkImageView still alive");
    if (it->second.bound_mem != 0ULL) {
        auto mit = g_drv->memories.find(it->second.bound_mem);
        FUZZ_ASSERT(mit != g_drv->memories.end() && mit->second.bound_children > 0u,
                    "bound memory vanished before VkImage");
        --mit->second.bound_children;
    }
    g_drv->images.erase(it);
}

VKAPI_ATTR void VKAPI_CALL m_get_img_req(VkDevice, VkImage img, VkMemoryRequirements* req) {
    FUZZ_ASSERT(g_drv->images.contains(h2u(img)), "vkGetImageMemoryRequirements unknown VkImage");
    req->size = 4096ULL;
    req->alignment = 4096ULL;
    req->memoryTypeBits = 0x3u;
}

VKAPI_ATTR VkResult VKAPI_CALL m_bind_img(VkDevice, VkImage img, VkDeviceMemory mem, VkDeviceSize off) {
    auto iit = g_drv->images.find(h2u(img));
    auto mit = g_drv->memories.find(h2u(mem));
    FUZZ_ASSERT(iit != g_drv->images.end(), "vkBindImageMemory unknown VkImage");
    FUZZ_ASSERT(mit != g_drv->memories.end(), "vkBindImageMemory unknown VkDeviceMemory");
    FUZZ_ASSERT(iit->second.bound_mem == 0ULL, "double-bind VkImage");
    FUZZ_ASSERT((off % 4096ULL) == 0ULL, "misaligned vkBindImageMemory");
    FUZZ_ASSERT(off <= mit->second.size && 4096ULL <= mit->second.size - off, "OOB vkBindImageMemory");
    iit->second.bound_mem = mit->first;
    ++mit->second.bound_children;
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL m_create_iv(
    VkDevice, const VkImageViewCreateInfo* ci, const VkAllocationCallbacks*, VkImageView* out) {
    auto iit = g_drv->images.find(h2u(ci->image));
    FUZZ_ASSERT(iit != g_drv->images.end(), "vkCreateImageView unknown VkImage");
    const uint64_t id = g_drv->alloc_id();
    g_drv->image_views.emplace(id, MockImgViewObj{iit->first, 0u});
    ++iit->second.view_refs;
    *out = u2h<VkImageView>(id);
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL m_destroy_iv(VkDevice, VkImageView iv, const VkAllocationCallbacks*) {
    if (iv == VK_NULL_HANDLE) {
        return;
    }
    auto it = g_drv->image_views.find(h2u(iv));
    FUZZ_ASSERT(it != g_drv->image_views.end(), "double-destroy or unknown VkImageView");
    FUZZ_ASSERT(it->second.fb_refs == 0u, "vkDestroyImageView while VkFramebuffer still alive");
    auto iit = g_drv->images.find(it->second.image);
    FUZZ_ASSERT(iit != g_drv->images.end() && iit->second.view_refs > 0u, "image vanished before VkImageView");
    --iit->second.view_refs;
    g_drv->image_views.erase(it);
}

// --- Simple tracked objects ---
template <typename H>
VkResult create_in_set(std::unordered_set<uint64_t>& s, H* out) {
    const uint64_t id = g_drv->alloc_id();
    s.insert(id);
    *out = u2h<H>(id);
    return VK_SUCCESS;
}

template <typename H>
void destroy_in_set(std::unordered_set<uint64_t>& s, H h, const char* name) {
    if (h == VK_NULL_HANDLE) {
        return;
    }
    const size_t erased = s.erase(h2u(h));
    FUZZ_ASSERT(erased == 1u, name);
}

VKAPI_ATTR VkResult VKAPI_CALL m_create_sampler(
    VkDevice, const VkSamplerCreateInfo*, const VkAllocationCallbacks*, VkSampler* out) {
    return create_in_set(g_drv->samplers, out);
}
VKAPI_ATTR void VKAPI_CALL m_destroy_sampler(VkDevice, VkSampler h, const VkAllocationCallbacks*) {
    destroy_in_set(g_drv->samplers, h, "double-destroy VkSampler");
}
VKAPI_ATTR VkResult VKAPI_CALL m_create_shader(
    VkDevice, const VkShaderModuleCreateInfo* ci, const VkAllocationCallbacks*, VkShaderModule* out) {
    FUZZ_ASSERT(ci != nullptr && ci->codeSize >= 20u && (ci->codeSize % 4u) == 0u && ci->pCode != nullptr,
                "invalid SPIR-V reached host vkCreateShaderModule");
    return create_in_set(g_drv->shaders, out);
}
VKAPI_ATTR void VKAPI_CALL m_destroy_shader(VkDevice, VkShaderModule h, const VkAllocationCallbacks*) {
    destroy_in_set(g_drv->shaders, h, "double-destroy VkShaderModule");
}
VKAPI_ATTR VkResult VKAPI_CALL m_create_dsl(
    VkDevice, const VkDescriptorSetLayoutCreateInfo*, const VkAllocationCallbacks*, VkDescriptorSetLayout* out) {
    return create_in_set(g_drv->dsls, out);
}
VKAPI_ATTR void VKAPI_CALL m_destroy_dsl(VkDevice, VkDescriptorSetLayout h, const VkAllocationCallbacks*) {
    destroy_in_set(g_drv->dsls, h, "double-destroy VkDescriptorSetLayout");
}
VKAPI_ATTR VkResult VKAPI_CALL m_create_pl(
    VkDevice, const VkPipelineLayoutCreateInfo*, const VkAllocationCallbacks*, VkPipelineLayout* out) {
    return create_in_set(g_drv->pipe_layouts, out);
}
VKAPI_ATTR void VKAPI_CALL m_destroy_pl(VkDevice, VkPipelineLayout h, const VkAllocationCallbacks*) {
    destroy_in_set(g_drv->pipe_layouts, h, "double-destroy VkPipelineLayout");
}
VKAPI_ATTR VkResult VKAPI_CALL m_create_dp(
    VkDevice, const VkDescriptorPoolCreateInfo*, const VkAllocationCallbacks*, VkDescriptorPool* out) {
    return create_in_set(g_drv->desc_pools, out);
}
VKAPI_ATTR void VKAPI_CALL m_destroy_dp(VkDevice, VkDescriptorPool h, const VkAllocationCallbacks*) {
    if (h == VK_NULL_HANDLE) {
        return;
    }
    const uint64_t pid = h2u(h);
    std::erase_if(g_drv->desc_sets, [pid](const auto& kv) { return kv.second == pid; });
    destroy_in_set(g_drv->desc_pools, h, "double-destroy VkDescriptorPool");
}
VKAPI_ATTR VkResult VKAPI_CALL m_reset_dp(VkDevice, VkDescriptorPool h, VkDescriptorPoolResetFlags) {
    const uint64_t pid = h2u(h);
    FUZZ_ASSERT(g_drv->desc_pools.contains(pid), "vkResetDescriptorPool unknown pool");
    std::erase_if(g_drv->desc_sets, [pid](const auto& kv) { return kv.second == pid; });
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL m_alloc_ds(
    VkDevice, const VkDescriptorSetAllocateInfo* ai, VkDescriptorSet* out) {
    const uint64_t pid = h2u(ai->descriptorPool);
    FUZZ_ASSERT(g_drv->desc_pools.contains(pid), "vkAllocateDescriptorSets unknown pool");
    for (uint32_t i = 0u; i < ai->descriptorSetCount; ++i) {
        FUZZ_ASSERT(g_drv->dsls.contains(h2u(ai->pSetLayouts[i])), "vkAllocateDescriptorSets unknown layout");
        const uint64_t id = g_drv->alloc_id();
        g_drv->desc_sets.emplace(id, pid);
        out[i] = u2h<VkDescriptorSet>(id);
    }
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL m_free_ds(
    VkDevice, VkDescriptorPool p, uint32_t n, const VkDescriptorSet* sets) {
    const uint64_t pid = h2u(p);
    FUZZ_ASSERT(g_drv->desc_pools.contains(pid), "vkFreeDescriptorSets unknown pool");
    for (uint32_t i = 0u; i < n; ++i) {
        if (sets[i] == VK_NULL_HANDLE) {
            continue;
        }
        auto it = g_drv->desc_sets.find(h2u(sets[i]));
        FUZZ_ASSERT(it != g_drv->desc_sets.end() && it->second == pid, "vkFreeDescriptorSets unknown set");
        g_drv->desc_sets.erase(it);
    }
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL m_update_ds(
    VkDevice, uint32_t wc, const VkWriteDescriptorSet* w, uint32_t cc, const VkCopyDescriptorSet* c) {
    for (uint32_t i = 0u; i < wc; ++i) {
        FUZZ_ASSERT(g_drv->desc_sets.contains(h2u(w[i].dstSet)), "vkUpdateDescriptorSets unknown dstSet");
    }
    for (uint32_t i = 0u; i < cc; ++i) {
        FUZZ_ASSERT(g_drv->desc_sets.contains(h2u(c[i].srcSet)), "vkUpdateDescriptorSets unknown srcSet");
        FUZZ_ASSERT(g_drv->desc_sets.contains(h2u(c[i].dstSet)), "vkUpdateDescriptorSets unknown copy dstSet");
    }
}
VKAPI_ATTR VkResult VKAPI_CALL m_create_tpl(
    VkDevice, const VkDescriptorUpdateTemplateCreateInfo*, const VkAllocationCallbacks*, VkDescriptorUpdateTemplate* out) {
    return create_in_set(g_drv->templates, out);
}
VKAPI_ATTR void VKAPI_CALL m_destroy_tpl(VkDevice, VkDescriptorUpdateTemplate h, const VkAllocationCallbacks*) {
    destroy_in_set(g_drv->templates, h, "double-destroy VkDescriptorUpdateTemplate");
}
VKAPI_ATTR void VKAPI_CALL m_update_ds_tpl(
    VkDevice, VkDescriptorSet ds, VkDescriptorUpdateTemplate tpl, const void*) {
    FUZZ_ASSERT(g_drv->desc_sets.contains(h2u(ds)), "vkUpdateDescriptorSetWithTemplate unknown ds");
    FUZZ_ASSERT(g_drv->templates.contains(h2u(tpl)), "vkUpdateDescriptorSetWithTemplate unknown tpl");
}
VKAPI_ATTR VkResult VKAPI_CALL m_create_rp(
    VkDevice, const VkRenderPassCreateInfo*, const VkAllocationCallbacks*, VkRenderPass* out) {
    return create_in_set(g_drv->render_passes, out);
}
VKAPI_ATTR VkResult VKAPI_CALL m_create_rp2(
    VkDevice, const VkRenderPassCreateInfo2*, const VkAllocationCallbacks*, VkRenderPass* out) {
    return create_in_set(g_drv->render_passes, out);
}
VKAPI_ATTR void VKAPI_CALL m_destroy_rp(VkDevice, VkRenderPass h, const VkAllocationCallbacks*) {
    destroy_in_set(g_drv->render_passes, h, "double-destroy VkRenderPass");
}
VKAPI_ATTR VkResult VKAPI_CALL m_create_fb(
    VkDevice, const VkFramebufferCreateInfo* ci, const VkAllocationCallbacks*, VkFramebuffer* out) {
    FUZZ_ASSERT(g_drv->render_passes.contains(h2u(ci->renderPass)), "vkCreateFramebuffer unknown renderPass");
    MockFbObj fb{};
    if ((ci->flags & VK_FRAMEBUFFER_CREATE_IMAGELESS_BIT) == 0u && ci->pAttachments != nullptr) {
        for (uint32_t i = 0u; i < ci->attachmentCount; ++i) {
            auto vit = g_drv->image_views.find(h2u(ci->pAttachments[i]));
            FUZZ_ASSERT(vit != g_drv->image_views.end(), "vkCreateFramebuffer unknown VkImageView");
            ++vit->second.fb_refs;
            fb.views.push_back(vit->first);
        }
    }
    const uint64_t id = g_drv->alloc_id();
    g_drv->framebuffers.emplace(id, std::move(fb));
    *out = u2h<VkFramebuffer>(id);
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL m_destroy_fb(VkDevice, VkFramebuffer h, const VkAllocationCallbacks*) {
    if (h == VK_NULL_HANDLE) {
        return;
    }
    auto it = g_drv->framebuffers.find(h2u(h));
    FUZZ_ASSERT(it != g_drv->framebuffers.end(), "double-destroy or unknown VkFramebuffer");
    for (uint64_t vid : it->second.views) {
        auto vit = g_drv->image_views.find(vid);
        FUZZ_ASSERT(vit != g_drv->image_views.end() && vit->second.fb_refs > 0u, "view vanished before VkFramebuffer");
        --vit->second.fb_refs;
    }
    g_drv->framebuffers.erase(it);
}
VKAPI_ATTR VkResult VKAPI_CALL m_create_cpipes(
    VkDevice, VkPipelineCache, uint32_t n, const VkComputePipelineCreateInfo* cis, const VkAllocationCallbacks*, VkPipeline* out) {
    for (uint32_t i = 0u; i < n; ++i) {
        FUZZ_ASSERT(g_drv->shaders.contains(h2u(cis[i].stage.module)), "vkCreateComputePipelines unknown shader");
        FUZZ_ASSERT(g_drv->pipe_layouts.contains(h2u(cis[i].layout)), "vkCreateComputePipelines unknown layout");
        const uint64_t id = g_drv->alloc_id();
        g_drv->pipelines.insert(id);
        out[i] = u2h<VkPipeline>(id);
    }
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL m_create_gpipes(
    VkDevice, VkPipelineCache, uint32_t n, const VkGraphicsPipelineCreateInfo* cis, const VkAllocationCallbacks*, VkPipeline* out) {
    for (uint32_t i = 0u; i < n; ++i) {
        FUZZ_ASSERT(g_drv->pipe_layouts.contains(h2u(cis[i].layout)), "vkCreateGraphicsPipelines unknown layout");
        for (uint32_t s = 0u; s < cis[i].stageCount; ++s) {
            FUZZ_ASSERT(g_drv->shaders.contains(h2u(cis[i].pStages[s].module)), "vkCreateGraphicsPipelines unknown shader");
        }
        const uint64_t id = g_drv->alloc_id();
        g_drv->pipelines.insert(id);
        out[i] = u2h<VkPipeline>(id);
    }
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL m_destroy_pipe(VkDevice, VkPipeline h, const VkAllocationCallbacks*) {
    destroy_in_set(g_drv->pipelines, h, "double-destroy VkPipeline");
}
VKAPI_ATTR VkResult VKAPI_CALL m_create_cp(
    VkDevice, const VkCommandPoolCreateInfo*, const VkAllocationCallbacks*, VkCommandPool* out) {
    return create_in_set(g_drv->cmd_pools, out);
}
VKAPI_ATTR void VKAPI_CALL m_destroy_cp(VkDevice, VkCommandPool h, const VkAllocationCallbacks*) {
    if (h == VK_NULL_HANDLE) {
        return;
    }
    const uint64_t pid = h2u(h);
    std::erase_if(g_drv->cmd_bufs, [pid](const auto& kv) { return kv.second == pid; });
    destroy_in_set(g_drv->cmd_pools, h, "double-destroy VkCommandPool");
}
VKAPI_ATTR VkResult VKAPI_CALL m_reset_cp(VkDevice, VkCommandPool h, VkCommandPoolResetFlags) {
    FUZZ_ASSERT(g_drv->cmd_pools.contains(h2u(h)), "vkResetCommandPool unknown pool");
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL m_alloc_cbs(
    VkDevice, const VkCommandBufferAllocateInfo* ai, VkCommandBuffer* out) {
    const uint64_t pid = h2u(ai->commandPool);
    FUZZ_ASSERT(g_drv->cmd_pools.contains(pid), "vkAllocateCommandBuffers unknown pool");
    for (uint32_t i = 0u; i < ai->commandBufferCount; ++i) {
        const uint64_t id = g_drv->alloc_id();
        g_drv->cmd_bufs.emplace(id, pid);
        out[i] = u2h<VkCommandBuffer>(id);
    }
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL m_free_cbs(
    VkDevice, VkCommandPool p, uint32_t n, const VkCommandBuffer* cbs) {
    const uint64_t pid = h2u(p);
    FUZZ_ASSERT(g_drv->cmd_pools.contains(pid), "vkFreeCommandBuffers unknown pool");
    for (uint32_t i = 0u; i < n; ++i) {
        if (cbs[i] == VK_NULL_HANDLE) {
            continue;
        }
        auto it = g_drv->cmd_bufs.find(h2u(cbs[i]));
        FUZZ_ASSERT(it != g_drv->cmd_bufs.end() && it->second == pid, "vkFreeCommandBuffers unknown cb");
        g_drv->cmd_bufs.erase(it);
    }
}
VKAPI_ATTR VkResult VKAPI_CALL m_begin_cb(VkCommandBuffer cb, const VkCommandBufferBeginInfo*) {
    FUZZ_ASSERT(g_drv->cmd_bufs.contains(h2u(cb)), "vkBeginCommandBuffer unknown cb");
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL m_end_cb(VkCommandBuffer cb) {
    FUZZ_ASSERT(g_drv->cmd_bufs.contains(h2u(cb)), "vkEndCommandBuffer unknown cb");
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL m_reset_cb(VkCommandBuffer cb, VkCommandBufferResetFlags) {
    FUZZ_ASSERT(g_drv->cmd_bufs.contains(h2u(cb)), "vkResetCommandBuffer unknown cb");
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL m_create_fence(
    VkDevice, const VkFenceCreateInfo*, const VkAllocationCallbacks*, VkFence* out) {
    return create_in_set(g_drv->fences, out);
}
VKAPI_ATTR void VKAPI_CALL m_destroy_fence(VkDevice, VkFence h, const VkAllocationCallbacks*) {
    destroy_in_set(g_drv->fences, h, "double-destroy VkFence");
}
VKAPI_ATTR VkResult VKAPI_CALL m_reset_fences(VkDevice, uint32_t n, const VkFence* fs) {
    for (uint32_t i = 0u; i < n; ++i) {
        FUZZ_ASSERT(g_drv->fences.contains(h2u(fs[i])), "vkResetFences unknown fence");
    }
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL m_wait_fences(VkDevice, uint32_t n, const VkFence* fs, VkBool32, uint64_t) {
    for (uint32_t i = 0u; i < n; ++i) {
        FUZZ_ASSERT(g_drv->fences.contains(h2u(fs[i])), "vkWaitForFences unknown fence");
    }
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL m_fence_status(VkDevice, VkFence f) {
    FUZZ_ASSERT(g_drv->fences.contains(h2u(f)), "vkGetFenceStatus unknown fence");
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL m_create_sem(
    VkDevice, const VkSemaphoreCreateInfo*, const VkAllocationCallbacks*, VkSemaphore* out) {
    return create_in_set(g_drv->semaphores, out);
}
VKAPI_ATTR void VKAPI_CALL m_destroy_sem(VkDevice, VkSemaphore h, const VkAllocationCallbacks*) {
    destroy_in_set(g_drv->semaphores, h, "double-destroy VkSemaphore");
}
VKAPI_ATTR VkResult VKAPI_CALL m_get_sem_val(VkDevice, VkSemaphore s, uint64_t* v) {
    FUZZ_ASSERT(g_drv->semaphores.contains(h2u(s)), "vkGetSemaphoreCounterValue unknown sem");
    *v = 1ULL;
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL m_wait_sems(VkDevice, const VkSemaphoreWaitInfo* wi, uint64_t) {
    for (uint32_t i = 0u; i < wi->semaphoreCount; ++i) {
        FUZZ_ASSERT(g_drv->semaphores.contains(h2u(wi->pSemaphores[i])), "vkWaitSemaphores unknown sem");
    }
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL m_signal_sem(VkDevice, const VkSemaphoreSignalInfo* si) {
    FUZZ_ASSERT(g_drv->semaphores.contains(h2u(si->semaphore)), "vkSignalSemaphore unknown sem");
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL m_create_event(
    VkDevice, const VkEventCreateInfo*, const VkAllocationCallbacks*, VkEvent* out) {
    return create_in_set(g_drv->events, out);
}
VKAPI_ATTR void VKAPI_CALL m_destroy_event(VkDevice, VkEvent h, const VkAllocationCallbacks*) {
    destroy_in_set(g_drv->events, h, "double-destroy VkEvent");
}
VKAPI_ATTR VkResult VKAPI_CALL m_set_event(VkDevice, VkEvent e) {
    FUZZ_ASSERT(g_drv->events.contains(h2u(e)), "vkSetEvent unknown event");
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL m_reset_event(VkDevice, VkEvent e) {
    FUZZ_ASSERT(g_drv->events.contains(h2u(e)), "vkResetEvent unknown event");
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL m_event_status(VkDevice, VkEvent e) {
    FUZZ_ASSERT(g_drv->events.contains(h2u(e)), "vkGetEventStatus unknown event");
    return VK_EVENT_SET;
}
VKAPI_ATTR VkResult VKAPI_CALL m_create_qp(
    VkDevice, const VkQueryPoolCreateInfo*, const VkAllocationCallbacks*, VkQueryPool* out) {
    return create_in_set(g_drv->query_pools, out);
}
VKAPI_ATTR void VKAPI_CALL m_destroy_qp(VkDevice, VkQueryPool h, const VkAllocationCallbacks*) {
    destroy_in_set(g_drv->query_pools, h, "double-destroy VkQueryPool");
}
VKAPI_ATTR VkResult VKAPI_CALL m_get_qp_results(
    VkDevice, VkQueryPool qp, uint32_t, uint32_t, size_t data_size, void* data, VkDeviceSize, VkQueryResultFlags) {
    FUZZ_ASSERT(g_drv->query_pools.contains(h2u(qp)), "vkGetQueryPoolResults unknown qp");
    if (data != nullptr && data_size > 0u) {
        std::memset(data, 0, data_size);
    }
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL m_reset_qp(VkDevice, VkQueryPool qp, uint32_t, uint32_t) {
    FUZZ_ASSERT(g_drv->query_pools.contains(h2u(qp)), "vkResetQueryPool unknown qp");
}
VKAPI_ATTR VkResult VKAPI_CALL m_queue_submit(VkQueue, uint32_t sc, const VkSubmitInfo* subs, VkFence f) {
    if (f != VK_NULL_HANDLE) {
        FUZZ_ASSERT(g_drv->fences.contains(h2u(f)), "vkQueueSubmit unknown fence");
    }
    for (uint32_t i = 0u; i < sc; ++i) {
        for (uint32_t j = 0u; j < subs[i].commandBufferCount; ++j) {
            FUZZ_ASSERT(g_drv->cmd_bufs.contains(h2u(subs[i].pCommandBuffers[j])), "vkQueueSubmit unknown cb");
        }
    }
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL m_queue_submit2(VkQueue, uint32_t sc, const VkSubmitInfo2* subs, VkFence f) {
    if (f != VK_NULL_HANDLE) {
        FUZZ_ASSERT(g_drv->fences.contains(h2u(f)), "vkQueueSubmit2 unknown fence");
    }
    for (uint32_t i = 0u; i < sc; ++i) {
        for (uint32_t j = 0u; j < subs[i].commandBufferInfoCount; ++j) {
            FUZZ_ASSERT(g_drv->cmd_bufs.contains(h2u(subs[i].pCommandBufferInfos[j].commandBuffer)),
                        "vkQueueSubmit2 unknown cb");
        }
    }
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL m_device_wait_idle(VkDevice) {
    fuzz_invariant_fail("vkDeviceWaitIdle MUST NEVER be called during per-session teardown");
}

// --- Command recording hooks (validate handles are live) ---
VKAPI_ATTR void VKAPI_CALL m_cmd_bind_pipe(VkCommandBuffer cb, VkPipelineBindPoint, VkPipeline p) {
    FUZZ_ASSERT(g_drv->cmd_bufs.contains(h2u(cb)) && g_drv->pipelines.contains(h2u(p)), "vkCmdBindPipeline bad handle");
}
VKAPI_ATTR void VKAPI_CALL m_cmd_bind_ds(
    VkCommandBuffer cb, VkPipelineBindPoint, VkPipelineLayout pl, uint32_t, uint32_t n, const VkDescriptorSet* ds, uint32_t, const uint32_t*) {
    FUZZ_ASSERT(g_drv->cmd_bufs.contains(h2u(cb)) && g_drv->pipe_layouts.contains(h2u(pl)), "vkCmdBindDescriptorSets bad handle");
    for (uint32_t i = 0u; i < n; ++i) {
        FUZZ_ASSERT(g_drv->desc_sets.contains(h2u(ds[i])), "vkCmdBindDescriptorSets unknown ds");
    }
}
VKAPI_ATTR void VKAPI_CALL m_cmd_push_const(VkCommandBuffer cb, VkPipelineLayout pl, VkShaderStageFlags, uint32_t, uint32_t, const void*) {
    FUZZ_ASSERT(g_drv->cmd_bufs.contains(h2u(cb)) && g_drv->pipe_layouts.contains(h2u(pl)), "vkCmdPushConstants bad handle");
}
VKAPI_ATTR void VKAPI_CALL m_cmd_bind_ib(VkCommandBuffer cb, VkBuffer b, VkDeviceSize, VkIndexType) {
    FUZZ_ASSERT(g_drv->cmd_bufs.contains(h2u(cb)) && g_drv->buffers.contains(h2u(b)), "vkCmdBindIndexBuffer bad handle");
}
VKAPI_ATTR void VKAPI_CALL m_cmd_bind_vb(VkCommandBuffer cb, uint32_t, uint32_t n, const VkBuffer* bs, const VkDeviceSize*) {
    FUZZ_ASSERT(g_drv->cmd_bufs.contains(h2u(cb)), "vkCmdBindVertexBuffers bad cb");
    for (uint32_t i = 0u; i < n; ++i) {
        FUZZ_ASSERT(g_drv->buffers.contains(h2u(bs[i])), "vkCmdBindVertexBuffers unknown buf");
    }
}
VKAPI_ATTR void VKAPI_CALL m_cmd_copy_buf(VkCommandBuffer cb, VkBuffer s, VkBuffer d, uint32_t, const VkBufferCopy*) {
    FUZZ_ASSERT(g_drv->cmd_bufs.contains(h2u(cb)) && g_drv->buffers.contains(h2u(s)) && g_drv->buffers.contains(h2u(d)),
                "vkCmdCopyBuffer bad handle");
}
VKAPI_ATTR void VKAPI_CALL m_cmd_copy_img(VkCommandBuffer cb, VkImage s, VkImageLayout, VkImage d, VkImageLayout, uint32_t, const VkImageCopy*) {
    FUZZ_ASSERT(g_drv->cmd_bufs.contains(h2u(cb)) && g_drv->images.contains(h2u(s)) && g_drv->images.contains(h2u(d)),
                "vkCmdCopyImage bad handle");
}
VKAPI_ATTR void VKAPI_CALL m_cmd_copy_b2i(VkCommandBuffer cb, VkBuffer s, VkImage d, VkImageLayout, uint32_t, const VkBufferImageCopy*) {
    FUZZ_ASSERT(g_drv->cmd_bufs.contains(h2u(cb)) && g_drv->buffers.contains(h2u(s)) && g_drv->images.contains(h2u(d)),
                "vkCmdCopyBufferToImage bad handle");
}
VKAPI_ATTR void VKAPI_CALL m_cmd_copy_i2b(VkCommandBuffer cb, VkImage s, VkImageLayout, VkBuffer d, uint32_t, const VkBufferImageCopy*) {
    FUZZ_ASSERT(g_drv->cmd_bufs.contains(h2u(cb)) && g_drv->images.contains(h2u(s)) && g_drv->buffers.contains(h2u(d)),
                "vkCmdCopyImageToBuffer bad handle");
}
VKAPI_ATTR void VKAPI_CALL m_cmd_update_buf(VkCommandBuffer cb, VkBuffer d, VkDeviceSize, VkDeviceSize, const void*) {
    FUZZ_ASSERT(g_drv->cmd_bufs.contains(h2u(cb)) && g_drv->buffers.contains(h2u(d)), "vkCmdUpdateBuffer bad handle");
}
VKAPI_ATTR void VKAPI_CALL m_cmd_fill_buf(VkCommandBuffer cb, VkBuffer d, VkDeviceSize, VkDeviceSize, uint32_t) {
    FUZZ_ASSERT(g_drv->cmd_bufs.contains(h2u(cb)) && g_drv->buffers.contains(h2u(d)), "vkCmdFillBuffer bad handle");
}
VKAPI_ATTR void VKAPI_CALL m_cmd_draw(VkCommandBuffer cb, uint32_t, uint32_t, uint32_t, uint32_t) {
    FUZZ_ASSERT(g_drv->cmd_bufs.contains(h2u(cb)), "vkCmdDraw bad cb");
}
VKAPI_ATTR void VKAPI_CALL m_cmd_draw_indexed(VkCommandBuffer cb, uint32_t, uint32_t, uint32_t, int32_t, uint32_t) {
    FUZZ_ASSERT(g_drv->cmd_bufs.contains(h2u(cb)), "vkCmdDrawIndexed bad cb");
}
VKAPI_ATTR void VKAPI_CALL m_cmd_dispatch(VkCommandBuffer cb, uint32_t, uint32_t, uint32_t) {
    FUZZ_ASSERT(g_drv->cmd_bufs.contains(h2u(cb)), "vkCmdDispatch bad cb");
}
VKAPI_ATTR void VKAPI_CALL m_cmd_barrier(
    VkCommandBuffer cb, VkPipelineStageFlags, VkPipelineStageFlags, VkDependencyFlags,
    uint32_t, const VkMemoryBarrier*, uint32_t bc, const VkBufferMemoryBarrier* bm,
    uint32_t ic, const VkImageMemoryBarrier* im) {
    FUZZ_ASSERT(g_drv->cmd_bufs.contains(h2u(cb)), "vkCmdPipelineBarrier bad cb");
    for (uint32_t i = 0u; i < bc; ++i) {
        FUZZ_ASSERT(g_drv->buffers.contains(h2u(bm[i].buffer)), "vkCmdPipelineBarrier unknown buf");
    }
    for (uint32_t i = 0u; i < ic; ++i) {
        FUZZ_ASSERT(g_drv->images.contains(h2u(im[i].image)), "vkCmdPipelineBarrier unknown img");
    }
}
VKAPI_ATTR void VKAPI_CALL m_cmd_barrier2(VkCommandBuffer cb, const VkDependencyInfo* di) {
    FUZZ_ASSERT(g_drv->cmd_bufs.contains(h2u(cb)), "vkCmdPipelineBarrier2 bad cb");
    for (uint32_t i = 0u; i < di->bufferMemoryBarrierCount; ++i) {
        FUZZ_ASSERT(g_drv->buffers.contains(h2u(di->pBufferMemoryBarriers[i].buffer)), "vkCmdPipelineBarrier2 unknown buf");
    }
    for (uint32_t i = 0u; i < di->imageMemoryBarrierCount; ++i) {
        FUZZ_ASSERT(g_drv->images.contains(h2u(di->pImageMemoryBarriers[i].image)), "vkCmdPipelineBarrier2 unknown img");
    }
}
VKAPI_ATTR void VKAPI_CALL m_cmd_begin_rp(VkCommandBuffer cb, const VkRenderPassBeginInfo* bi, VkSubpassContents) {
    FUZZ_ASSERT(g_drv->cmd_bufs.contains(h2u(cb)) && g_drv->render_passes.contains(h2u(bi->renderPass)) &&
                    g_drv->framebuffers.contains(h2u(bi->framebuffer)),
                "vkCmdBeginRenderPass bad handle");
}
VKAPI_ATTR void VKAPI_CALL m_cmd_end_rp(VkCommandBuffer cb) {
    FUZZ_ASSERT(g_drv->cmd_bufs.contains(h2u(cb)), "vkCmdEndRenderPass bad cb");
}
VKAPI_ATTR void VKAPI_CALL m_cmd_begin_rendering(VkCommandBuffer cb, const VkRenderingInfo*) {
    FUZZ_ASSERT(g_drv->cmd_bufs.contains(h2u(cb)), "vkCmdBeginRendering bad cb");
}
VKAPI_ATTR void VKAPI_CALL m_cmd_end_rendering(VkCommandBuffer cb) {
    FUZZ_ASSERT(g_drv->cmd_bufs.contains(h2u(cb)), "vkCmdEndRendering bad cb");
}
VKAPI_ATTR void VKAPI_CALL m_cmd_set_vp(VkCommandBuffer cb, uint32_t, uint32_t, const VkViewport*) {
    FUZZ_ASSERT(g_drv->cmd_bufs.contains(h2u(cb)), "vkCmdSetViewport bad cb");
}
VKAPI_ATTR void VKAPI_CALL m_cmd_set_sc(VkCommandBuffer cb, uint32_t, uint32_t, const VkRect2D*) {
    FUZZ_ASSERT(g_drv->cmd_bufs.contains(h2u(cb)), "vkCmdSetScissor bad cb");
}

qiv::gfx::QivVkDispatchTable build_mock_dispatch() noexcept {
    qiv::gfx::QivVkDispatchTable vk{};
    vk.vkDeviceWaitIdle = &m_device_wait_idle;
    vk.vkAllocateMemory = &m_alloc_mem;
    vk.vkFreeMemory = &m_free_mem;
    vk.vkMapMemory = &m_map_mem;
    vk.vkUnmapMemory = &m_unmap_mem;
    vk.vkFlushMappedMemoryRanges = &m_flush_ranges;
    vk.vkInvalidateMappedMemoryRanges = &m_inval_ranges;
    vk.vkCreateBuffer = &m_create_buf;
    vk.vkDestroyBuffer = &m_destroy_buf;
    vk.vkGetBufferMemoryRequirements = &m_get_buf_req;
    vk.vkBindBufferMemory = &m_bind_buf;
    vk.vkCreateBufferView = &m_create_bv;
    vk.vkDestroyBufferView = &m_destroy_bv;
    vk.vkCreateImage = &m_create_img;
    vk.vkDestroyImage = &m_destroy_img;
    vk.vkGetImageMemoryRequirements = &m_get_img_req;
    vk.vkBindImageMemory = &m_bind_img;
    vk.vkCreateImageView = &m_create_iv;
    vk.vkDestroyImageView = &m_destroy_iv;
    vk.vkCreateSampler = &m_create_sampler;
    vk.vkDestroySampler = &m_destroy_sampler;
    vk.vkCreateShaderModule = &m_create_shader;
    vk.vkDestroyShaderModule = &m_destroy_shader;
    vk.vkCreateDescriptorSetLayout = &m_create_dsl;
    vk.vkDestroyDescriptorSetLayout = &m_destroy_dsl;
    vk.vkCreatePipelineLayout = &m_create_pl;
    vk.vkDestroyPipelineLayout = &m_destroy_pl;
    vk.vkCreateDescriptorPool = &m_create_dp;
    vk.vkDestroyDescriptorPool = &m_destroy_dp;
    vk.vkResetDescriptorPool = &m_reset_dp;
    vk.vkAllocateDescriptorSets = &m_alloc_ds;
    vk.vkFreeDescriptorSets = &m_free_ds;
    vk.vkUpdateDescriptorSets = &m_update_ds;
    vk.vkCreateDescriptorUpdateTemplate = &m_create_tpl;
    vk.vkDestroyDescriptorUpdateTemplate = &m_destroy_tpl;
    vk.vkUpdateDescriptorSetWithTemplate = &m_update_ds_tpl;
    vk.vkCreateRenderPass = &m_create_rp;
    vk.vkCreateRenderPass2 = &m_create_rp2;
    vk.vkDestroyRenderPass = &m_destroy_rp;
    vk.vkCreateFramebuffer = &m_create_fb;
    vk.vkDestroyFramebuffer = &m_destroy_fb;
    vk.vkCreateComputePipelines = &m_create_cpipes;
    vk.vkCreateGraphicsPipelines = &m_create_gpipes;
    vk.vkDestroyPipeline = &m_destroy_pipe;
    vk.vkCreateCommandPool = &m_create_cp;
    vk.vkDestroyCommandPool = &m_destroy_cp;
    vk.vkResetCommandPool = &m_reset_cp;
    vk.vkAllocateCommandBuffers = &m_alloc_cbs;
    vk.vkFreeCommandBuffers = &m_free_cbs;
    vk.vkBeginCommandBuffer = &m_begin_cb;
    vk.vkEndCommandBuffer = &m_end_cb;
    vk.vkResetCommandBuffer = &m_reset_cb;
    vk.vkCreateFence = &m_create_fence;
    vk.vkDestroyFence = &m_destroy_fence;
    vk.vkResetFences = &m_reset_fences;
    vk.vkWaitForFences = &m_wait_fences;
    vk.vkGetFenceStatus = &m_fence_status;
    vk.vkCreateSemaphore = &m_create_sem;
    vk.vkDestroySemaphore = &m_destroy_sem;
    vk.vkGetSemaphoreCounterValue = &m_get_sem_val;
    vk.vkWaitSemaphores = &m_wait_sems;
    vk.vkSignalSemaphore = &m_signal_sem;
    vk.vkCreateEvent = &m_create_event;
    vk.vkDestroyEvent = &m_destroy_event;
    vk.vkSetEvent = &m_set_event;
    vk.vkResetEvent = &m_reset_event;
    vk.vkGetEventStatus = &m_event_status;
    vk.vkCreateQueryPool = &m_create_qp;
    vk.vkDestroyQueryPool = &m_destroy_qp;
    vk.vkGetQueryPoolResults = &m_get_qp_results;
    vk.vkResetQueryPool = &m_reset_qp;
    vk.vkQueueSubmit = &m_queue_submit;
    vk.vkQueueSubmit2 = &m_queue_submit2;
    vk.vkCmdBindPipeline = &m_cmd_bind_pipe;
    vk.vkCmdBindDescriptorSets = &m_cmd_bind_ds;
    vk.vkCmdPushConstants = &m_cmd_push_const;
    vk.vkCmdBindIndexBuffer = &m_cmd_bind_ib;
    vk.vkCmdBindVertexBuffers = &m_cmd_bind_vb;
    vk.vkCmdCopyBuffer = &m_cmd_copy_buf;
    vk.vkCmdCopyImage = &m_cmd_copy_img;
    vk.vkCmdCopyBufferToImage = &m_cmd_copy_b2i;
    vk.vkCmdCopyImageToBuffer = &m_cmd_copy_i2b;
    vk.vkCmdUpdateBuffer = &m_cmd_update_buf;
    vk.vkCmdFillBuffer = &m_cmd_fill_buf;
    vk.vkCmdDraw = &m_cmd_draw;
    vk.vkCmdDrawIndexed = &m_cmd_draw_indexed;
    vk.vkCmdDispatch = &m_cmd_dispatch;
    vk.vkCmdPipelineBarrier = &m_cmd_barrier;
    vk.vkCmdPipelineBarrier2 = &m_cmd_barrier2;
    vk.vkCmdBeginRenderPass = &m_cmd_begin_rp;
    vk.vkCmdEndRenderPass = &m_cmd_end_rp;
    vk.vkCmdBeginRendering = &m_cmd_begin_rendering;
    vk.vkCmdEndRendering = &m_cmd_end_rendering;
    vk.vkCmdSetViewport = &m_cmd_set_vp;
    vk.vkCmdSetScissor = &m_cmd_set_sc;
    return vk;
}

constexpr uint32_t kGuidedOpcodes[] = {
    QIV_VK_OP_QIV_QUERY_HOST_CAPS,
    QIV_VK_OP_vkCreateBuffer,
    QIV_VK_OP_vkDestroyBuffer,
    QIV_VK_OP_vkGetBufferMemoryRequirements,
    QIV_VK_OP_vkBindBufferMemory,
    QIV_VK_OP_vkBindBufferMemory2,
    QIV_VK_OP_vkCreateBufferView,
    QIV_VK_OP_vkDestroyBufferView,
    QIV_VK_OP_vkCreateImage,
    QIV_VK_OP_vkDestroyImage,
    QIV_VK_OP_vkGetImageMemoryRequirements,
    QIV_VK_OP_vkBindImageMemory,
    QIV_VK_OP_vkBindImageMemory2,
    QIV_VK_OP_vkCreateImageView,
    QIV_VK_OP_vkDestroyImageView,
    QIV_VK_OP_vkCreateSampler,
    QIV_VK_OP_vkDestroySampler,
    QIV_VK_OP_vkAllocateMemory,
    QIV_VK_OP_vkFreeMemory,
    QIV_VK_OP_QIV_MEMORY_UPLOAD,
    QIV_VK_OP_QIV_MEMORY_DOWNLOAD,
    QIV_VK_OP_vkCreateShaderModule,
    QIV_VK_OP_vkDestroyShaderModule,
    QIV_VK_OP_vkCreateDescriptorSetLayout,
    QIV_VK_OP_vkDestroyDescriptorSetLayout,
    QIV_VK_OP_vkCreatePipelineLayout,
    QIV_VK_OP_vkDestroyPipelineLayout,
    QIV_VK_OP_vkCreateDescriptorPool,
    QIV_VK_OP_vkDestroyDescriptorPool,
    QIV_VK_OP_vkResetDescriptorPool,
    QIV_VK_OP_vkAllocateDescriptorSets,
    QIV_VK_OP_vkFreeDescriptorSets,
    QIV_VK_OP_vkUpdateDescriptorSets,
    QIV_VK_OP_vkCreateDescriptorUpdateTemplate,
    QIV_VK_OP_vkDestroyDescriptorUpdateTemplate,
    QIV_VK_OP_vkUpdateDescriptorSetWithTemplate,
    QIV_VK_OP_vkCreateRenderPass,
    QIV_VK_OP_vkCreateRenderPass2,
    QIV_VK_OP_vkDestroyRenderPass,
    QIV_VK_OP_vkCreateFramebuffer,
    QIV_VK_OP_vkDestroyFramebuffer,
    QIV_VK_OP_vkCreateComputePipelines,
    QIV_VK_OP_vkCreateGraphicsPipelines,
    QIV_VK_OP_vkDestroyPipeline,
    QIV_VK_OP_vkCreateCommandPool,
    QIV_VK_OP_vkDestroyCommandPool,
    QIV_VK_OP_vkResetCommandPool,
    QIV_VK_OP_vkAllocateCommandBuffers,
    QIV_VK_OP_vkFreeCommandBuffers,
    QIV_VK_OP_QIV_CMD_BUFFER_BLOB,
    QIV_VK_OP_vkQueueSubmit,
    QIV_VK_OP_vkQueueSubmit2,
    QIV_VK_OP_vkCreateFence,
    QIV_VK_OP_vkDestroyFence,
    QIV_VK_OP_vkResetFences,
    QIV_VK_OP_vkWaitForFences,
    QIV_VK_OP_vkGetFenceStatus,
    QIV_VK_OP_vkCreateSemaphore,
    QIV_VK_OP_vkDestroySemaphore,
    QIV_VK_OP_vkCreateEvent,
    QIV_VK_OP_vkDestroyEvent,
    QIV_VK_OP_vkCreateQueryPool,
    QIV_VK_OP_vkDestroyQueryPool,
    QIV_VK_OP_vkGetQueryPoolResults,
    QIV_VK_OP_vkResetQueryPool,
};

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    if (size < 2u) {
        return 0;
    }

    static const qiv::gfx::QivVkDispatchTable kMockVk = build_mock_dispatch();
    StatefulMockDriver drv{};
    g_drv = &drv;

    auto reg = std::make_shared<qiv::gfx::VulkanSessionRegistry>();
    reg->max_global_memory_bytes = 16ULL << 20;
    reg->max_global_mapped_bytes = 4ULL << 20;
    reg->max_global_handles = 256u;

    std::mutex queue_mu;
    std::atomic<uint32_t> live_handles{0u};
    std::atomic<uint64_t> next_serial{1ULL};
    std::atomic<uint64_t> submissions{0ULL};

    qiv::gfx::VulkanHostServices svc{};
    svc.device = u2h<VkDevice>(0xDEADBEEFULL);
    svc.queue = u2h<VkQueue>(0xCAFEBABEULL);
    svc.graphics_queue_family = 0u;
    svc.vk = &kMockVk;
    svc.memory_properties.memoryTypeCount = 2u;
    svc.memory_properties.memoryTypes[0].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    svc.memory_properties.memoryTypes[1].propertyFlags =
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    svc.device_local_type_index = 0u;
    svc.host_coherent_type_index = 1u;
    svc.device_local_type_mask = 0x1u;
    svc.host_coherent_type_mask = 0x2u;
    svc.timeline_semaphore_enabled = true;
    svc.dynamic_rendering_enabled = true;
    svc.imageless_framebuffer_enabled = true;
    svc.inline_uniform_block_enabled = true;
    svc.queue_mutex = &queue_mu;
    svc.live_vk_handles = &live_handles;
    svc.next_sync_serial = &next_serial;
    svc.vk_submissions_count = &submissions;
    svc.host_caps.struct_version = qiv::gfx::kQivVkHostCapsVersion;
    svc.host_caps.api_version = VK_API_VERSION_1_3;
    svc.host_caps.wire_protocol_version = QIV_VK_WIRE_PROTOCOL_VERSION;
    svc.host_caps.opcode_table_hash = QIV_VK_OPCODE_TABLE_HASH;
    svc.session_registry = reg;

    qiv::gfx::VulkanWireDecoder decoder(svc);
    std::vector<uint8_t> reply;
    std::vector<uint8_t> pkt_buf;

    const bool guided_mode = ((data[0] & 1u) != 0u);
    size_t pos = 1u;
    uint64_t seq = 1ULL;
    uint32_t pkt_count = 0u;

    while (pos < size && pkt_count < 64u) {
        ++pkt_count;
        if (!guided_mode) {
            if (size - pos < 2u) {
                break;
            }
            const uint16_t len = static_cast<uint16_t>(data[pos]) |
                                 (static_cast<uint16_t>(data[pos + 1u]) << 8u);
            pos += 2u;
            const size_t take = std::min<size_t>(len, size - pos);
            (void)decoder.dispatch_packet(std::span<const uint8_t>(data + pos, take), reply);
            pos += take;
        } else {
            if (size - pos < 3u) {
                break;
            }
            const uint32_t opcode = kGuidedOpcodes[data[pos] % std::size(kGuidedOpcodes)];
            const uint16_t body_len = static_cast<uint16_t>(data[pos + 1u]) |
                                      (static_cast<uint16_t>(data[pos + 2u]) << 8u);
            pos += 3u;
            const size_t take = std::min<size_t>(body_len, size - pos);
            pkt_buf.resize(sizeof(QivVkPacketHeader) + take);
            QivVkPacketHeader hdr{};
            hdr.opcode = opcode;
            hdr.packet_len = static_cast<uint32_t>(pkt_buf.size());
            hdr.sync_id = seq++;
            std::memcpy(pkt_buf.data(), &hdr, sizeof(hdr));
            if (take > 0u) {
                std::memcpy(pkt_buf.data() + sizeof(hdr), data + pos, take);
            }
            pos += take;
            (void)decoder.dispatch_packet(pkt_buf, reply);
        }

        if (decoder.session_poisoned()) {
            // Verify fail-closed guarantee: a subsequent valid handshake MUST fail with VK_ERROR_DEVICE_LOST.
            qiv::gfx::VkWireWriter hw;
            const QivVkHandshakeRequest hs{};
            (void)hw.write_pod(hs);
            const auto hpkt = hw.finish_packet(QIV_VK_OP_QIV_QUERY_HOST_CAPS, seq++);
            (void)decoder.dispatch_packet(hpkt, reply);
            QivVkReplyHeader rh{};
            FUZZ_ASSERT(qiv::gfx::VkWireReader::open_reply(reply, rh).has_value() &&
                            rh.vk_result == VK_ERROR_DEVICE_LOST,
                        "poisoned session failed to reject follow-up packet with VK_ERROR_DEVICE_LOST");
            break;
        }
    }

    decoder.destroy_all();

    FUZZ_ASSERT(drv.all_empty(), "mock driver handles leaked after destroy_all()");
    FUZZ_ASSERT(live_handles.load(std::memory_order_acquire) == 0u, "live_handles != 0 after destroy_all()");
    FUZZ_ASSERT(reg->global_memory_bytes.load(std::memory_order_acquire) == 0ULL,
                "global_memory_bytes leaked after destroy_all()");
    FUZZ_ASSERT(reg->global_mapped_bytes.load(std::memory_order_acquire) == 0ULL,
                "global_mapped_bytes leaked after destroy_all()");
    FUZZ_ASSERT(reg->tracked_memory_uid_count() == 0u,
                "per-uid memory quota leaked after destroy_all()");
    FUZZ_ASSERT(decoder.resource_table().total_memory_bytes() == 0ULL,
                "session total_memory_bytes leaked after destroy_all()");
    FUZZ_ASSERT(decoder.resource_table().host_visible_memory_bytes() == 0ULL,
                "session host_visible_memory_bytes leaked after destroy_all()");
    FUZZ_ASSERT(decoder.resource_table().swapchain_binding_count() == 0u,
                "swapchain bindings leaked after destroy_all()");
    FUZZ_ASSERT(reg->global_handles.load(std::memory_order_acquire) == 0u,
                "global_handles leaked after destroy_all()");

    g_drv = nullptr;
    return 0;
}

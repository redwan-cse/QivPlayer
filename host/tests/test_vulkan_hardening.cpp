// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Phase 7A.5 Wave 2 Vulkan decoder hardening unit tests (S2.3+ lifetimes, pools, draw-state, semaphores, caps).

#include <catch2/catch_test_macros.hpp>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#ifndef VK_USE_PLATFORM_WIN32_KHR
#define VK_USE_PLATFORM_WIN32_KHR
#endif
#endif
#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include <vulkan/vulkan.h>

#include "gfx/vulkan_cmd_replay.hpp"
#include "gfx/vulkan_resource_table.hpp"
#include "gfx/vulkan_sync_thread.hpp"
#include "gfx/vulkan_wire_decoder.hpp"
#include "gfx/vulkan_wire_recorder.hpp"
#include "hardware/qiv/vulkan/vk_cmd_recorder.hpp"
#include "vk_qiv_opcodes.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

struct W2MockState {
    std::mutex mu;
    uint64_t next_handle = 0x50000ULL;

    // Fence control: any fence in `signaled_fences` (or with `signal_all_fences == true`)
    // reports VK_SUCCESS in wait_hook; otherwise VK_TIMEOUT.
    bool signal_all_fences = false;
    std::unordered_set<uint64_t> signaled_fences;
    std::vector<uint64_t> submitted_fences;
    std::unordered_map<uint64_t, uint64_t> alloc_sizes;
    std::vector<uint8_t> map_backing = std::vector<uint8_t>(65536u, 0u);

    std::atomic<uint32_t> destroy_buf_calls{0u};
    std::atomic<uint32_t> destroy_bv_calls{0u};
    std::atomic<uint32_t> destroy_img_calls{0u};
    std::atomic<uint32_t> destroy_iv_calls{0u};
    std::atomic<uint32_t> destroy_fb_calls{0u};
    std::atomic<uint32_t> destroy_sampler_calls{0u};
    std::atomic<uint32_t> destroy_rp_calls{0u};
    std::atomic<uint32_t> destroy_fence_calls{0u};
    std::atomic<uint32_t> destroy_sem_calls{0u};
    std::atomic<uint32_t> destroy_qp_calls{0u};
    std::atomic<uint32_t> free_mem_calls{0u};
    std::atomic<uint32_t> queue_submit_calls{0u};
    std::atomic<uint32_t> begin_cb_calls{0u};
    std::atomic<uint32_t> reset_cb_calls{0u};
    std::atomic<uint32_t> free_cb_calls{0u};
    std::atomic<uint32_t> reset_cp_calls{0u};
    std::atomic<uint32_t> destroy_cp_calls{0u};
    std::atomic<uint32_t> free_ds_calls{0u};
    std::atomic<uint32_t> reset_dp_calls{0u};
    std::atomic<uint32_t> destroy_dp_calls{0u};
    std::atomic<uint32_t> update_ds_calls{0u};
    std::atomic<uint32_t> update_ds_tmpl_calls{0u};
    std::atomic<uint32_t> reset_qp_calls{0u};
    std::atomic<uint32_t> reset_fences_calls{0u};
    std::atomic<uint32_t> cmd_draw_calls{0u};
    std::atomic<uint32_t> cmd_draw_indexed_calls{0u};
    std::atomic<uint32_t> cmd_dispatch_calls{0u};
    std::atomic<uint32_t> cmd_push_constants_calls{0u};
    std::atomic<uint32_t> signal_sem_calls{0u};
    std::atomic<VkResult> next_submit_result{VK_SUCCESS};

    // Ordered destruction log and submitted CB handle log (protected by mu).
    std::vector<std::pair<std::string, uint64_t>> destroy_order;
    std::vector<uint64_t> submitted_cb_handles;

    void log_destroy(const char* tag, uint64_t native_raw = 0ULL) {
        std::lock_guard lock(mu);
        destroy_order.emplace_back(tag, native_raw);
    }

    int index_of_destroy(const char* tag, uint64_t native_raw = 0ULL) {
        std::lock_guard lock(mu);
        for (size_t i = 0u; i < destroy_order.size(); ++i) {
            if (destroy_order[i].first == tag &&
                (native_raw == 0ULL || destroy_order[i].second == native_raw)) {
                return static_cast<int>(i);
            }
        }
        return -1;
    }

    void signal_fence_raw(uint64_t fence_raw) {
        std::lock_guard lock(mu);
        signaled_fences.insert(fence_raw);
    }

    void signal_all() {
        std::lock_guard lock(mu);
        signal_all_fences = true;
    }
};

W2MockState* g_w2_mock = nullptr;

template <typename HandleT>
HandleT w2_alloc_handle() noexcept {
    std::lock_guard lock(g_w2_mock->mu);
    return reinterpret_cast<HandleT>(static_cast<uintptr_t>(g_w2_mock->next_handle++));
}

VKAPI_ATTR VkResult VKAPI_CALL w2_allocate_memory(
    VkDevice, const VkMemoryAllocateInfo* ai, const VkAllocationCallbacks*, VkDeviceMemory* out) {
    *out = w2_alloc_handle<VkDeviceMemory>();
    if (ai != nullptr) {
        std::lock_guard lock(g_w2_mock->mu);
        g_w2_mock->alloc_sizes[static_cast<uint64_t>(reinterpret_cast<uintptr_t>(*out))] = ai->allocationSize;
    }
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL w2_free_memory(VkDevice, VkDeviceMemory mem, const VkAllocationCallbacks*) {
    g_w2_mock->free_mem_calls.fetch_add(1u, std::memory_order_acq_rel);
    const uint64_t raw = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(mem));
    {
        std::lock_guard lock(g_w2_mock->mu);
        g_w2_mock->alloc_sizes.erase(raw);
        g_w2_mock->destroy_order.emplace_back("memory", raw);
    }
}
VKAPI_ATTR VkResult VKAPI_CALL w2_map_memory(
    VkDevice, VkDeviceMemory mem, VkDeviceSize, VkDeviceSize, VkMemoryMapFlags, void** ppData) {
    std::lock_guard lock(g_w2_mock->mu);
    const auto it = g_w2_mock->alloc_sizes.find(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(mem)));
    const size_t needed = (it != g_w2_mock->alloc_sizes.end()) ? static_cast<size_t>(it->second) : 65536u;
    if (g_w2_mock->map_backing.size() < needed) {
        g_w2_mock->map_backing.resize(needed, 0u);
    }
    *ppData = g_w2_mock->map_backing.data();
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL w2_unmap_memory(VkDevice, VkDeviceMemory) {}
VKAPI_ATTR VkResult VKAPI_CALL w2_create_buffer(
    VkDevice, const VkBufferCreateInfo*, const VkAllocationCallbacks*, VkBuffer* out) {
    *out = w2_alloc_handle<VkBuffer>();
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL w2_destroy_buffer(VkDevice, VkBuffer, const VkAllocationCallbacks*) {
    g_w2_mock->destroy_buf_calls.fetch_add(1u, std::memory_order_acq_rel);
    g_w2_mock->log_destroy("buffer");
}
VKAPI_ATTR void VKAPI_CALL w2_get_buf_reqs(VkDevice, VkBuffer, VkMemoryRequirements* reqs) {
    reqs->size = 4096ULL;
    reqs->alignment = 256ULL;
    reqs->memoryTypeBits = 0x3u;
}
VKAPI_ATTR VkResult VKAPI_CALL w2_bind_buf_mem(VkDevice, VkBuffer, VkDeviceMemory, VkDeviceSize) {
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL w2_create_buf_view(
    VkDevice, const VkBufferViewCreateInfo*, const VkAllocationCallbacks*, VkBufferView* out) {
    *out = w2_alloc_handle<VkBufferView>();
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL w2_destroy_buf_view(VkDevice, VkBufferView, const VkAllocationCallbacks*) {
    g_w2_mock->destroy_bv_calls.fetch_add(1u, std::memory_order_acq_rel);
    g_w2_mock->log_destroy("buffer_view");
}
VKAPI_ATTR VkResult VKAPI_CALL w2_create_image(
    VkDevice, const VkImageCreateInfo*, const VkAllocationCallbacks*, VkImage* out) {
    *out = w2_alloc_handle<VkImage>();
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL w2_destroy_image(VkDevice, VkImage, const VkAllocationCallbacks*) {
    g_w2_mock->destroy_img_calls.fetch_add(1u, std::memory_order_acq_rel);
    g_w2_mock->log_destroy("image");
}
VKAPI_ATTR void VKAPI_CALL w2_get_img_reqs(VkDevice, VkImage, VkMemoryRequirements* reqs) {
    reqs->size = 8192ULL;
    reqs->alignment = 4096ULL;
    reqs->memoryTypeBits = 0x3u;
}
VKAPI_ATTR VkResult VKAPI_CALL w2_bind_img_mem(VkDevice, VkImage, VkDeviceMemory, VkDeviceSize) {
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL w2_create_img_view(
    VkDevice, const VkImageViewCreateInfo*, const VkAllocationCallbacks*, VkImageView* out) {
    *out = w2_alloc_handle<VkImageView>();
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL w2_destroy_img_view(VkDevice, VkImageView, const VkAllocationCallbacks*) {
    g_w2_mock->destroy_iv_calls.fetch_add(1u, std::memory_order_acq_rel);
    g_w2_mock->log_destroy("image_view");
}
VKAPI_ATTR VkResult VKAPI_CALL w2_create_sampler(
    VkDevice, const VkSamplerCreateInfo*, const VkAllocationCallbacks*, VkSampler* out) {
    *out = w2_alloc_handle<VkSampler>();
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL w2_destroy_sampler(VkDevice, VkSampler, const VkAllocationCallbacks*) {
    g_w2_mock->destroy_sampler_calls.fetch_add(1u, std::memory_order_acq_rel);
    g_w2_mock->log_destroy("sampler");
}
VKAPI_ATTR VkResult VKAPI_CALL w2_create_rp(
    VkDevice, const VkRenderPassCreateInfo*, const VkAllocationCallbacks*, VkRenderPass* out) {
    *out = w2_alloc_handle<VkRenderPass>();
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL w2_destroy_rp(VkDevice, VkRenderPass, const VkAllocationCallbacks*) {
    g_w2_mock->destroy_rp_calls.fetch_add(1u, std::memory_order_acq_rel);
    g_w2_mock->log_destroy("render_pass");
}
VKAPI_ATTR VkResult VKAPI_CALL w2_create_fb(
    VkDevice, const VkFramebufferCreateInfo*, const VkAllocationCallbacks*, VkFramebuffer* out) {
    *out = w2_alloc_handle<VkFramebuffer>();
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL w2_destroy_fb(VkDevice, VkFramebuffer, const VkAllocationCallbacks*) {
    g_w2_mock->destroy_fb_calls.fetch_add(1u, std::memory_order_acq_rel);
    g_w2_mock->log_destroy("framebuffer");
}
VKAPI_ATTR VkResult VKAPI_CALL w2_create_dsl(
    VkDevice, const VkDescriptorSetLayoutCreateInfo*, const VkAllocationCallbacks*, VkDescriptorSetLayout* out) {
    *out = w2_alloc_handle<VkDescriptorSetLayout>();
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL w2_destroy_dsl(VkDevice, VkDescriptorSetLayout, const VkAllocationCallbacks*) {}
VKAPI_ATTR VkResult VKAPI_CALL w2_create_pl(
    VkDevice, const VkPipelineLayoutCreateInfo*, const VkAllocationCallbacks*, VkPipelineLayout* out) {
    *out = w2_alloc_handle<VkPipelineLayout>();
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL w2_destroy_pl(VkDevice, VkPipelineLayout, const VkAllocationCallbacks*) {}
VKAPI_ATTR VkResult VKAPI_CALL w2_create_dp(
    VkDevice, const VkDescriptorPoolCreateInfo*, const VkAllocationCallbacks*, VkDescriptorPool* out) {
    *out = w2_alloc_handle<VkDescriptorPool>();
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL w2_destroy_dp(VkDevice, VkDescriptorPool, const VkAllocationCallbacks*) {
    g_w2_mock->destroy_dp_calls.fetch_add(1u, std::memory_order_acq_rel);
}
VKAPI_ATTR VkResult VKAPI_CALL w2_reset_dp(VkDevice, VkDescriptorPool, VkDescriptorPoolResetFlags) {
    g_w2_mock->reset_dp_calls.fetch_add(1u, std::memory_order_acq_rel);
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL w2_alloc_ds(
    VkDevice, const VkDescriptorSetAllocateInfo* ai, VkDescriptorSet* out) {
    for (uint32_t i = 0u; i < ai->descriptorSetCount; ++i) {
        out[i] = w2_alloc_handle<VkDescriptorSet>();
    }
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL w2_free_ds(VkDevice, VkDescriptorPool, uint32_t, const VkDescriptorSet*) {
    g_w2_mock->free_ds_calls.fetch_add(1u, std::memory_order_acq_rel);
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL w2_update_ds(
    VkDevice, uint32_t, const VkWriteDescriptorSet*, uint32_t, const VkCopyDescriptorSet*) {
    g_w2_mock->update_ds_calls.fetch_add(1u, std::memory_order_acq_rel);
}
VKAPI_ATTR VkResult VKAPI_CALL w2_create_dut(
    VkDevice, const VkDescriptorUpdateTemplateCreateInfo*, const VkAllocationCallbacks*,
    VkDescriptorUpdateTemplate* out) {
    *out = w2_alloc_handle<VkDescriptorUpdateTemplate>();
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL w2_destroy_dut(VkDevice, VkDescriptorUpdateTemplate, const VkAllocationCallbacks*) {}
VKAPI_ATTR void VKAPI_CALL w2_update_ds_tmpl(VkDevice, VkDescriptorSet, VkDescriptorUpdateTemplate, const void*) {
    g_w2_mock->update_ds_tmpl_calls.fetch_add(1u, std::memory_order_acq_rel);
}
VKAPI_ATTR VkResult VKAPI_CALL w2_create_cp(
    VkDevice, const VkCommandPoolCreateInfo*, const VkAllocationCallbacks*, VkCommandPool* out) {
    *out = w2_alloc_handle<VkCommandPool>();
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL w2_destroy_cp(VkDevice, VkCommandPool, const VkAllocationCallbacks*) {
    g_w2_mock->destroy_cp_calls.fetch_add(1u, std::memory_order_acq_rel);
}
VKAPI_ATTR VkResult VKAPI_CALL w2_reset_cp(VkDevice, VkCommandPool, VkCommandPoolResetFlags) {
    g_w2_mock->reset_cp_calls.fetch_add(1u, std::memory_order_acq_rel);
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL w2_alloc_cbs(
    VkDevice, const VkCommandBufferAllocateInfo* ai, VkCommandBuffer* out) {
    for (uint32_t i = 0u; i < ai->commandBufferCount; ++i) {
        out[i] = w2_alloc_handle<VkCommandBuffer>();
    }
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL w2_free_cbs(VkDevice, VkCommandPool, uint32_t, const VkCommandBuffer*) {
    g_w2_mock->free_cb_calls.fetch_add(1u, std::memory_order_acq_rel);
}
VKAPI_ATTR VkResult VKAPI_CALL w2_begin_cb(VkCommandBuffer, const VkCommandBufferBeginInfo*) {
    g_w2_mock->begin_cb_calls.fetch_add(1u, std::memory_order_acq_rel);
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL w2_end_cb(VkCommandBuffer) { return VK_SUCCESS; }
VKAPI_ATTR VkResult VKAPI_CALL w2_reset_cb(VkCommandBuffer, VkCommandBufferResetFlags) {
    g_w2_mock->reset_cb_calls.fetch_add(1u, std::memory_order_acq_rel);
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL w2_create_qp(
    VkDevice, const VkQueryPoolCreateInfo*, const VkAllocationCallbacks*, VkQueryPool* out) {
    *out = w2_alloc_handle<VkQueryPool>();
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL w2_destroy_qp(VkDevice, VkQueryPool, const VkAllocationCallbacks*) {
    g_w2_mock->destroy_qp_calls.fetch_add(1u, std::memory_order_acq_rel);
}
VKAPI_ATTR void VKAPI_CALL w2_reset_qp(VkDevice, VkQueryPool, uint32_t, uint32_t) {
    g_w2_mock->reset_qp_calls.fetch_add(1u, std::memory_order_acq_rel);
}
VKAPI_ATTR void VKAPI_CALL w2_cmd_write_ts(VkCommandBuffer, VkPipelineStageFlagBits, VkQueryPool, uint32_t) {}
VKAPI_ATTR void VKAPI_CALL w2_cmd_fill_buffer(VkCommandBuffer, VkBuffer, VkDeviceSize, VkDeviceSize, uint32_t) {}
VKAPI_ATTR void VKAPI_CALL w2_cmd_bind_ds(
    VkCommandBuffer, VkPipelineBindPoint, VkPipelineLayout, uint32_t, uint32_t, const VkDescriptorSet*,
    uint32_t, const uint32_t*) {}
VKAPI_ATTR void VKAPI_CALL w2_cmd_begin_rp(VkCommandBuffer, const VkRenderPassBeginInfo*, VkSubpassContents) {}
VKAPI_ATTR void VKAPI_CALL w2_cmd_next_subpass(VkCommandBuffer, VkSubpassContents) {}
VKAPI_ATTR void VKAPI_CALL w2_cmd_end_rp(VkCommandBuffer) {}
VKAPI_ATTR void VKAPI_CALL w2_cmd_begin_rendering(VkCommandBuffer, const VkRenderingInfo*) {}
VKAPI_ATTR void VKAPI_CALL w2_cmd_end_rendering(VkCommandBuffer) {}
VKAPI_ATTR void VKAPI_CALL w2_cmd_execute_commands(VkCommandBuffer, uint32_t, const VkCommandBuffer*) {}
VKAPI_ATTR VkResult VKAPI_CALL w2_create_shader(
    VkDevice, const VkShaderModuleCreateInfo*, const VkAllocationCallbacks*, VkShaderModule* out) {
    *out = w2_alloc_handle<VkShaderModule>();
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL w2_destroy_shader(VkDevice, VkShaderModule, const VkAllocationCallbacks*) {}
VKAPI_ATTR VkResult VKAPI_CALL w2_create_compute_pipes(
    VkDevice, VkPipelineCache, uint32_t count, const VkComputePipelineCreateInfo*,
    const VkAllocationCallbacks*, VkPipeline* out) {
    for (uint32_t i = 0u; i < count; ++i) {
        out[i] = w2_alloc_handle<VkPipeline>();
    }
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL w2_create_graphics_pipes(
    VkDevice, VkPipelineCache, uint32_t count, const VkGraphicsPipelineCreateInfo*,
    const VkAllocationCallbacks*, VkPipeline* out) {
    for (uint32_t i = 0u; i < count; ++i) {
        out[i] = w2_alloc_handle<VkPipeline>();
    }
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL w2_destroy_pipe(VkDevice, VkPipeline, const VkAllocationCallbacks*) {}
VKAPI_ATTR void VKAPI_CALL w2_cmd_bind_pipe(VkCommandBuffer, VkPipelineBindPoint, VkPipeline) {}
VKAPI_ATTR void VKAPI_CALL w2_cmd_bind_vb(
    VkCommandBuffer, uint32_t, uint32_t, const VkBuffer*, const VkDeviceSize*) {}
VKAPI_ATTR void VKAPI_CALL w2_cmd_bind_ib(VkCommandBuffer, VkBuffer, VkDeviceSize, VkIndexType) {}
VKAPI_ATTR void VKAPI_CALL w2_cmd_draw(VkCommandBuffer, uint32_t, uint32_t, uint32_t, uint32_t) {
    g_w2_mock->cmd_draw_calls.fetch_add(1u, std::memory_order_acq_rel);
}
VKAPI_ATTR void VKAPI_CALL w2_cmd_draw_indexed(
    VkCommandBuffer, uint32_t, uint32_t, uint32_t, int32_t, uint32_t) {
    g_w2_mock->cmd_draw_indexed_calls.fetch_add(1u, std::memory_order_acq_rel);
}
VKAPI_ATTR void VKAPI_CALL w2_cmd_dispatch(VkCommandBuffer, uint32_t, uint32_t, uint32_t) {
    g_w2_mock->cmd_dispatch_calls.fetch_add(1u, std::memory_order_acq_rel);
}
VKAPI_ATTR void VKAPI_CALL w2_cmd_push_constants(
    VkCommandBuffer, VkPipelineLayout, VkShaderStageFlags, uint32_t, uint32_t, const void*) {
    g_w2_mock->cmd_push_constants_calls.fetch_add(1u, std::memory_order_acq_rel);
}
VKAPI_ATTR VkResult VKAPI_CALL w2_create_fence(
    VkDevice, const VkFenceCreateInfo*, const VkAllocationCallbacks*, VkFence* out) {
    *out = w2_alloc_handle<VkFence>();
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL w2_reset_fences(VkDevice, uint32_t, const VkFence*) {
    g_w2_mock->reset_fences_calls.fetch_add(1u, std::memory_order_acq_rel);
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL w2_destroy_fence(VkDevice, VkFence, const VkAllocationCallbacks*) {
    g_w2_mock->destroy_fence_calls.fetch_add(1u, std::memory_order_acq_rel);
    g_w2_mock->log_destroy("fence");
}
VKAPI_ATTR VkResult VKAPI_CALL w2_create_sem(
    VkDevice, const VkSemaphoreCreateInfo*, const VkAllocationCallbacks*, VkSemaphore* out) {
    *out = w2_alloc_handle<VkSemaphore>();
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL w2_destroy_sem(VkDevice, VkSemaphore, const VkAllocationCallbacks*) {
    g_w2_mock->destroy_sem_calls.fetch_add(1u, std::memory_order_acq_rel);
    g_w2_mock->log_destroy("semaphore");
}
VKAPI_ATTR VkResult VKAPI_CALL w2_signal_sem(VkDevice, const VkSemaphoreSignalInfo*) {
    g_w2_mock->signal_sem_calls.fetch_add(1u, std::memory_order_acq_rel);
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL w2_queue_submit(
    VkQueue, uint32_t submit_count, const VkSubmitInfo* submits, VkFence fence) {
    const VkResult inject = g_w2_mock->next_submit_result.exchange(VK_SUCCESS, std::memory_order_acq_rel);
    if (inject != VK_SUCCESS) {
        return inject;
    }
    g_w2_mock->queue_submit_calls.fetch_add(1u, std::memory_order_acq_rel);
    std::lock_guard lock(g_w2_mock->mu);
    if (submits != nullptr) {
        for (uint32_t i = 0u; i < submit_count; ++i) {
            for (uint32_t c = 0u; c < submits[i].commandBufferCount; ++c) {
                g_w2_mock->submitted_cb_handles.push_back(
                    static_cast<uint64_t>(reinterpret_cast<uintptr_t>(submits[i].pCommandBuffers[c])));
            }
        }
    }
    if (fence != VK_NULL_HANDLE) {
        g_w2_mock->submitted_fences.push_back(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(fence)));
    }
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL w2_queue_submit2(
    VkQueue, uint32_t submit_count, const VkSubmitInfo2* submits, VkFence fence) {
    const VkResult inject = g_w2_mock->next_submit_result.exchange(VK_SUCCESS, std::memory_order_acq_rel);
    if (inject != VK_SUCCESS) {
        return inject;
    }
    g_w2_mock->queue_submit_calls.fetch_add(1u, std::memory_order_acq_rel);
    std::lock_guard lock(g_w2_mock->mu);
    if (submits != nullptr) {
        for (uint32_t i = 0u; i < submit_count; ++i) {
            for (uint32_t c = 0u; c < submits[i].commandBufferInfoCount; ++c) {
                g_w2_mock->submitted_cb_handles.push_back(
                    static_cast<uint64_t>(reinterpret_cast<uintptr_t>(
                        submits[i].pCommandBufferInfos[c].commandBuffer)));
            }
        }
    }
    if (fence != VK_NULL_HANDLE) {
        g_w2_mock->submitted_fences.push_back(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(fence)));
    }
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL w2_device_wait_idle(VkDevice) { return VK_SUCCESS; }

qiv::gfx::QivVkDispatchTable make_w2_mock_dispatch() noexcept {
    qiv::gfx::QivVkDispatchTable vk{};
    vk.vkAllocateMemory = &w2_allocate_memory;
    vk.vkFreeMemory = &w2_free_memory;
    vk.vkMapMemory = &w2_map_memory;
    vk.vkUnmapMemory = &w2_unmap_memory;
    vk.vkCreateBuffer = &w2_create_buffer;
    vk.vkDestroyBuffer = &w2_destroy_buffer;
    vk.vkGetBufferMemoryRequirements = &w2_get_buf_reqs;
    vk.vkBindBufferMemory = &w2_bind_buf_mem;
    vk.vkCreateBufferView = &w2_create_buf_view;
    vk.vkDestroyBufferView = &w2_destroy_buf_view;
    vk.vkCreateImage = &w2_create_image;
    vk.vkDestroyImage = &w2_destroy_image;
    vk.vkGetImageMemoryRequirements = &w2_get_img_reqs;
    vk.vkBindImageMemory = &w2_bind_img_mem;
    vk.vkCreateImageView = &w2_create_img_view;
    vk.vkDestroyImageView = &w2_destroy_img_view;
    vk.vkCreateSampler = &w2_create_sampler;
    vk.vkDestroySampler = &w2_destroy_sampler;
    vk.vkCreateRenderPass = &w2_create_rp;
    vk.vkDestroyRenderPass = &w2_destroy_rp;
    vk.vkCreateFramebuffer = &w2_create_fb;
    vk.vkDestroyFramebuffer = &w2_destroy_fb;
    vk.vkCreateDescriptorSetLayout = &w2_create_dsl;
    vk.vkDestroyDescriptorSetLayout = &w2_destroy_dsl;
    vk.vkCreatePipelineLayout = &w2_create_pl;
    vk.vkDestroyPipelineLayout = &w2_destroy_pl;
    vk.vkCreateDescriptorPool = &w2_create_dp;
    vk.vkDestroyDescriptorPool = &w2_destroy_dp;
    vk.vkResetDescriptorPool = &w2_reset_dp;
    vk.vkAllocateDescriptorSets = &w2_alloc_ds;
    vk.vkFreeDescriptorSets = &w2_free_ds;
    vk.vkUpdateDescriptorSets = &w2_update_ds;
    vk.vkCreateDescriptorUpdateTemplate = &w2_create_dut;
    vk.vkDestroyDescriptorUpdateTemplate = &w2_destroy_dut;
    vk.vkUpdateDescriptorSetWithTemplate = &w2_update_ds_tmpl;
    vk.vkCreateCommandPool = &w2_create_cp;
    vk.vkDestroyCommandPool = &w2_destroy_cp;
    vk.vkResetCommandPool = &w2_reset_cp;
    vk.vkAllocateCommandBuffers = &w2_alloc_cbs;
    vk.vkFreeCommandBuffers = &w2_free_cbs;
    vk.vkBeginCommandBuffer = &w2_begin_cb;
    vk.vkEndCommandBuffer = &w2_end_cb;
    vk.vkResetCommandBuffer = &w2_reset_cb;
    vk.vkCreateQueryPool = &w2_create_qp;
    vk.vkDestroyQueryPool = &w2_destroy_qp;
    vk.vkResetQueryPool = &w2_reset_qp;
    vk.vkCmdResetQueryPool = [](VkCommandBuffer, VkQueryPool, uint32_t, uint32_t) {};
    vk.vkCmdWriteTimestamp = &w2_cmd_write_ts;
    vk.vkCmdFillBuffer = &w2_cmd_fill_buffer;
    vk.vkCmdBindDescriptorSets = &w2_cmd_bind_ds;
    vk.vkCmdBeginRenderPass = &w2_cmd_begin_rp;
    vk.vkCmdNextSubpass = &w2_cmd_next_subpass;
    vk.vkCmdEndRenderPass = &w2_cmd_end_rp;
    vk.vkCmdBeginRendering = &w2_cmd_begin_rendering;
    vk.vkCmdEndRendering = &w2_cmd_end_rendering;
    vk.vkCmdExecuteCommands = &w2_cmd_execute_commands;
    vk.vkCreateShaderModule = &w2_create_shader;
    vk.vkDestroyShaderModule = &w2_destroy_shader;
    vk.vkCreateComputePipelines = &w2_create_compute_pipes;
    vk.vkCreateGraphicsPipelines = &w2_create_graphics_pipes;
    vk.vkDestroyPipeline = &w2_destroy_pipe;
    vk.vkCmdBindPipeline = &w2_cmd_bind_pipe;
    vk.vkCmdBindVertexBuffers = &w2_cmd_bind_vb;
    vk.vkCmdBindIndexBuffer = &w2_cmd_bind_ib;
    vk.vkCmdDraw = &w2_cmd_draw;
    vk.vkCmdDrawIndexed = &w2_cmd_draw_indexed;
    vk.vkCmdDispatch = &w2_cmd_dispatch;
    vk.vkCmdPushConstants = &w2_cmd_push_constants;
    vk.vkCreateFence = &w2_create_fence;
    vk.vkDestroyFence = &w2_destroy_fence;
    vk.vkResetFences = &w2_reset_fences;
    vk.vkCreateSemaphore = &w2_create_sem;
    vk.vkDestroySemaphore = &w2_destroy_sem;
    vk.vkSignalSemaphore = &w2_signal_sem;
    vk.vkQueueSubmit = &w2_queue_submit;
    vk.vkQueueSubmit2 = &w2_queue_submit2;
    vk.vkDeviceWaitIdle = &w2_device_wait_idle;
    return vk;
}

QivVkReplyHeader w2_dispatch(
    qiv::gfx::VulkanWireDecoder& dec,
    const std::vector<uint8_t>& pkt,
    std::optional<qiv::gfx::VkWireReader>& out_reader) {
    // Keep reply storage alive across out_reader's span lifetime (matches test_vulkan_backend.cpp).
    static thread_local std::deque<std::vector<uint8_t>> s_reply_ring;
    while (s_reply_ring.size() >= 64u) {
        s_reply_ring.pop_front();
    }
    auto& reply = s_reply_ring.emplace_back();
    REQUIRE(dec.dispatch_packet(pkt, reply));
    QivVkReplyHeader rh{};
    out_reader = qiv::gfx::VkWireReader::open_reply(reply, rh);
    REQUIRE(out_reader.has_value());
    return rh;
}

uint64_t w2_create_bound_buffer(
    qiv::gfx::VulkanWireDecoder& dec, uint64_t& seq, uint64_t bytes, uint64_t* out_mem_id = nullptr) {
    std::optional<qiv::gfx::VkWireReader> rr;
    uint64_t buf_id = 0ULL;
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(
            VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT |
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT));
        REQUIRE(w.write_pod<uint64_t>(bytes));
        REQUIRE(w.write_pod<uint32_t>(VK_SHARING_MODE_EXCLUSIVE));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateBuffer, seq++), rr).vk_result == VK_SUCCESS);
        REQUIRE(rr->read_pod(buf_id));
    }
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(buf_id));
        REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkGetBufferMemoryRequirements, seq++), rr).vk_result ==
                VK_SUCCESS);
    }
    uint64_t mem_id = 0ULL;
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(std::max<uint64_t>(4096ULL, bytes)));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkAllocateMemory, seq++), rr).vk_result == VK_SUCCESS);
        REQUIRE(rr->read_pod(mem_id));
    }
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(buf_id));
        REQUIRE(w.write_pod<uint64_t>(mem_id));
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkBindBufferMemory, seq++), rr).vk_result == VK_SUCCESS);
    }
    if (out_mem_id != nullptr) {
        *out_mem_id = mem_id;
    }
    return buf_id;
}

uint64_t w2_create_bound_image(
    qiv::gfx::VulkanWireDecoder& dec, uint64_t& seq, uint64_t* out_mem_id = nullptr) {
    std::optional<qiv::gfx::VkWireReader> rr;
    uint64_t img_id = 0ULL;
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_TYPE_2D));
        REQUIRE(w.write_pod<uint32_t>(VK_FORMAT_R8G8B8A8_UNORM));
        REQUIRE(w.write_pod<uint32_t>(32u));
        REQUIRE(w.write_pod<uint32_t>(32u));
        REQUIRE(w.write_pod<uint32_t>(1u));
        REQUIRE(w.write_pod<uint32_t>(1u));
        REQUIRE(w.write_pod<uint32_t>(1u));
        REQUIRE(w.write_pod<uint32_t>(VK_SAMPLE_COUNT_1_BIT));
        REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_TILING_OPTIMAL));
        REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT));
        REQUIRE(w.write_pod<uint32_t>(VK_SHARING_MODE_EXCLUSIVE));
        REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_LAYOUT_UNDEFINED));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateImage, seq++), rr).vk_result == VK_SUCCESS);
        REQUIRE(rr->read_pod(img_id));
    }
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(img_id));
        REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkGetImageMemoryRequirements, seq++), rr).vk_result ==
                VK_SUCCESS);
    }
    uint64_t mem_id = 0ULL;
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(8192ULL));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkAllocateMemory, seq++), rr).vk_result == VK_SUCCESS);
        REQUIRE(rr->read_pod(mem_id));
    }
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(img_id));
        REQUIRE(w.write_pod<uint64_t>(mem_id));
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkBindImageMemory, seq++), rr).vk_result == VK_SUCCESS);
    }
    if (out_mem_id != nullptr) {
        *out_mem_id = mem_id;
    }
    return img_id;
}

uint64_t w2_alloc_primary_cb(qiv::gfx::VulkanWireDecoder& dec, uint64_t& seq, uint64_t* out_pool = nullptr) {
    std::optional<qiv::gfx::VkWireReader> rr;
    uint64_t cp_id = 0ULL;
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateCommandPool, seq++), rr).vk_result == VK_SUCCESS);
        REQUIRE(rr->read_pod(cp_id));
    }
    uint64_t cb_id = 0ULL;
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(cp_id));
        REQUIRE(w.write_pod<uint32_t>(VK_COMMAND_BUFFER_LEVEL_PRIMARY));
        REQUIRE(w.write_pod<uint32_t>(1u));
        REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkAllocateCommandBuffers, seq++), rr).vk_result ==
                VK_SUCCESS);
        const auto ids = rr->read_array<uint64_t>(4u);
        REQUIRE(ids.has_value());
        REQUIRE(ids->size() == 1u);
        cb_id = (*ids)[0];
    }
    if (out_pool != nullptr) {
        *out_pool = cp_id;
    }
    return cb_id;
}

void w2_submit_cb(qiv::gfx::VulkanWireDecoder& dec, uint64_t& seq, uint64_t cb_id, uint64_t fence_id = 0ULL) {
    std::optional<qiv::gfx::VkWireReader> rr;
    qiv::gfx::VkWireWriter w;
    REQUIRE(w.write_pod<uint32_t>(1u));
    REQUIRE(w.write_pod<uint64_t>(fence_id));
    REQUIRE(w.write_pod<uint64_t>(0ULL));
    REQUIRE(w.write_pod<uint64_t>(0ULL));
    const std::array<uint64_t, 1> cbs = {cb_id};
    REQUIRE(w.write_array<uint64_t>(cbs));
    REQUIRE(w.write_pod<uint64_t>(0ULL));
    REQUIRE(w.write_pod<uint8_t>(0u));
    REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkQueueSubmit, seq++), rr).vk_result == VK_SUCCESS);
}

void w2_send_nop_packet(qiv::gfx::VulkanWireDecoder& dec, uint64_t& seq) {
    std::optional<qiv::gfx::VkWireReader> rr;
    qiv::gfx::VkWireWriter w;
    REQUIRE(w.write_pod<uint64_t>(0ULL)); // vkDestroyFence(VK_NULL_HANDLE) is a valid no-op
    REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkDestroyFence, seq++), rr).vk_result == VK_SUCCESS);
}

} // namespace

TEST_CASE("S2.3 In-flight standalone destroys defer until last_use_serial completes and cascade cleanly",
          "[gfx][vulkan][lifetime]") {
    W2MockState state{};
    g_w2_mock = &state;
    const auto mock_vk = make_w2_mock_dispatch();
    auto reg = std::make_shared<qiv::gfx::VulkanSessionRegistry>();
    std::mutex queue_mu;
    std::atomic<uint32_t> live_handles{0u};
    std::atomic<uint64_t> next_sync_serial{1ULL};

    qiv::gfx::VulkanSyncThread sync_thread(
        [&](uint64_t fence_raw, uint64_t timeout_ns) -> int32_t {
            const auto deadline = std::chrono::steady_clock::now() +
                                  std::chrono::nanoseconds(std::min<uint64_t>(timeout_ns, 5ULL * 1000ULL * 1000ULL));
            while (true) {
                {
                    std::lock_guard lock(state.mu);
                    if (state.signal_all_fences || state.signaled_fences.contains(fence_raw)) {
                        return 0; // VK_SUCCESS
                    }
                }
                if (std::chrono::steady_clock::now() >= deadline) {
                    return 2; // VK_TIMEOUT
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        },
        [&](uint64_t fence_raw) {
            (void)fence_raw;
            live_handles.fetch_sub(1u, std::memory_order_relaxed);
        });

    auto make_svc = [&]() {
        qiv::gfx::VulkanHostServices svc{};
        svc.device = reinterpret_cast<VkDevice>(static_cast<uintptr_t>(0x2001u));
        svc.queue = reinterpret_cast<VkQueue>(static_cast<uintptr_t>(0x2002u));
        svc.vk = &mock_vk;
        svc.device_local_type_index = 0u;
        svc.host_coherent_type_index = 1u;
        svc.device_local_type_mask = 1u;
        svc.host_coherent_type_mask = 2u;
        svc.memory_properties.memoryTypeCount = 2u;
        svc.memory_properties.memoryTypes[0].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
        svc.memory_properties.memoryTypes[1].propertyFlags =
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        svc.sync_thread = &sync_thread;
        svc.queue_mutex = &queue_mu;
        svc.live_vk_handles = &live_handles;
        svc.next_sync_serial = &next_sync_serial;
        svc.session_registry = reg;
        return svc;
    };

    // 1 & 2. Buffer used in submitted CB: destroy while fence unsignaled defers native destroy,
    //        guest id vanishes immediately, signaling fence + next packet destroys exactly once.
    {
        qiv::gfx::VulkanWireDecoder dec(make_svc());
        uint64_t seq = 1ULL;
        uint64_t mem_id = 0ULL;
        const uint64_t buf_id = w2_create_bound_buffer(dec, seq, 4096ULL, &mem_id);
        const uint64_t cb_id = w2_alloc_primary_cb(dec, seq);

        qiv::vk::QivVkCmdRecorder rec;
        REQUIRE(rec.begin(VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr));
        rec.cmd_fill_buffer(reinterpret_cast<VkBuffer>(static_cast<uintptr_t>(buf_id)), 0ULL, 4096ULL, 0x1234u);
        REQUIRE(rec.end());
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(w2_dispatch(dec, rec.build_blob_packet(cb_id, seq++), rr).vk_result == VK_SUCCESS);

        w2_submit_cb(dec, seq, cb_id);
        const uint64_t submit_serial = dec.resource_table().last_sync_serial();
        REQUIRE(submit_serial > 0ULL);
        REQUIRE(sync_thread.completed_serial() < submit_serial);

        const uint32_t live_before_destroy = live_handles.load(std::memory_order_acquire);
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint64_t>(buf_id));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkDestroyBuffer, seq++), rr).vk_result == VK_SUCCESS);
        }
        // Native destroy must NOT have run while the fence is unsignaled!
        REQUIRE(state.destroy_buf_calls.load(std::memory_order_acquire) == 0u);
        // Guest id must be gone immediately (lookup fails).
        REQUIRE(dec.resource_table().find_buffer(buf_id) == nullptr);
        // Handle counter stays charged until native destroy actually runs.
        REQUIRE(live_handles.load(std::memory_order_acquire) == live_before_destroy);

        // Signal the submitted completion fence and wait for sync_thread to advance completed_serial.
        // Note: sync_thread destroys the internal completion fence (-1 handle) when it signals,
        // while the retired buffer stays queued until the next packet drains the retire queue.
        {
            std::lock_guard lock(state.mu);
            REQUIRE_FALSE(state.submitted_fences.empty());
            state.signaled_fences.insert(state.submitted_fences.back());
        }
        REQUIRE(sync_thread.wait_for_serial(submit_serial, 2000u));
        REQUIRE(state.destroy_buf_calls.load(std::memory_order_acquire) == 0u);
        REQUIRE(dec.resource_table().retire_queue_size() == 1u);
        const uint32_t live_after_fence_signal = live_handles.load(std::memory_order_acquire);
        REQUIRE(live_after_fence_signal == live_before_destroy - 1u);

        w2_send_nop_packet(dec, seq);

        REQUIRE(state.destroy_buf_calls.load(std::memory_order_acquire) == 1u);
        REQUIRE(dec.resource_table().retire_queue_size() == 0u);
        REQUIRE(live_handles.load(std::memory_order_acquire) == live_after_fence_signal - 1u);

        dec.destroy_all();
        REQUIRE(live_handles.load(std::memory_order_acquire) == 0u);
    }

    // 3. Resources reached ONLY via a DescriptorSet slot (sampler, image view, buffer, buffer view).
    {
        state.destroy_buf_calls.store(0u);
        state.destroy_bv_calls.store(0u);
        state.destroy_img_calls.store(0u);
        state.destroy_iv_calls.store(0u);
        state.destroy_sampler_calls.store(0u);
        state.free_mem_calls.store(0u);
        {
            std::lock_guard lock(state.mu);
            state.destroy_order.clear();
            state.submitted_fences.clear();
        }

        qiv::gfx::VulkanWireDecoder dec(make_svc());
        uint64_t seq = 1ULL;
        std::optional<qiv::gfx::VkWireReader> rr;

        uint64_t buf_mem = 0ULL;
        const uint64_t buf_id = w2_create_bound_buffer(dec, seq, 4096ULL, &buf_mem);
        uint64_t bv_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(VK_FORMAT_R32_UINT));
            REQUIRE(w.write_pod<uint64_t>(buf_id));
            REQUIRE(w.write_pod<uint64_t>(0ULL));
            REQUIRE(w.write_pod<uint64_t>(4096ULL));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateBufferView, seq++), rr).vk_result ==
                    VK_SUCCESS);
            REQUIRE(rr->read_pod(bv_id));
        }

        uint64_t img_mem = 0ULL;
        const uint64_t img_id = w2_create_bound_image(dec, seq, &img_mem);
        uint64_t iv_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint64_t>(img_id));
            REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_VIEW_TYPE_2D));
            REQUIRE(w.write_pod<uint32_t>(VK_FORMAT_R8G8B8A8_UNORM));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_ASPECT_COLOR_BIT));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateImageView, seq++), rr).vk_result == VK_SUCCESS);
            REQUIRE(rr->read_pod(iv_id));
        }

        uint64_t samp_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(VK_FILTER_LINEAR));
            REQUIRE(w.write_pod<uint32_t>(VK_FILTER_LINEAR));
            REQUIRE(w.write_pod<uint32_t>(VK_SAMPLER_MIPMAP_MODE_NEAREST));
            REQUIRE(w.write_pod<uint32_t>(VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE));
            REQUIRE(w.write_pod<uint32_t>(VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE));
            REQUIRE(w.write_pod<uint32_t>(VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE));
            REQUIRE(w.write_pod<float>(0.0f));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<float>(1.0f));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(VK_COMPARE_OP_NEVER));
            REQUIRE(w.write_pod<float>(0.0f));
            REQUIRE(w.write_pod<float>(0.0f));
            REQUIRE(w.write_pod<uint32_t>(VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateSampler, seq++), rr).vk_result == VK_SUCCESS);
            REQUIRE(rr->read_pod(samp_id));
        }

        uint64_t dsl_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(3u)); // 3 bindings: combined image sampler, storage buffer, texel buffer
            // binding 0: combined image sampler
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(VK_SHADER_STAGE_FRAGMENT_BIT));
            REQUIRE(w.write_pod<uint32_t>(0u));
            // binding 1: storage buffer
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(VK_DESCRIPTOR_TYPE_STORAGE_BUFFER));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(VK_SHADER_STAGE_FRAGMENT_BIT));
            REQUIRE(w.write_pod<uint32_t>(0u));
            // binding 2: uniform texel buffer (BufferView)
            REQUIRE(w.write_pod<uint32_t>(2u));
            REQUIRE(w.write_pod<uint32_t>(VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(VK_SHADER_STAGE_FRAGMENT_BIT));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateDescriptorSetLayout, seq++), rr).vk_result ==
                    VK_SUCCESS);
            REQUIRE(rr->read_pod(dsl_id));
        }

        uint64_t pl_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            const std::array<uint64_t, 1> dsls = {dsl_id};
            REQUIRE(w.write_array<uint64_t>(dsls));
            REQUIRE(w.write_pod<uint64_t>(0ULL));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreatePipelineLayout, seq++), rr).vk_result ==
                    VK_SUCCESS);
            REQUIRE(rr->read_pod(pl_id));
        }

        uint64_t dp_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            const std::array<qiv::gfx::vk_wire::WireDescriptorPoolSize, 3> ps = {{
                {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u},
                {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1u},
                {VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, 1u},
            }};
            REQUIRE(w.write_array<qiv::gfx::vk_wire::WireDescriptorPoolSize>(ps));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateDescriptorPool, seq++), rr).vk_result ==
                    VK_SUCCESS);
            REQUIRE(rr->read_pod(dp_id));
        }

        uint64_t ds_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint64_t>(dp_id));
            const std::array<uint64_t, 1> dsls = {dsl_id};
            REQUIRE(w.write_array<uint64_t>(dsls));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkAllocateDescriptorSets, seq++), rr).vk_result ==
                    VK_SUCCESS);
            const auto ids = rr->read_array<uint64_t>(4u);
            REQUIRE(ids.has_value());
            ds_id = (*ids)[0];
        }

        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(3u)); // 3 writes
            // write 0: combined image sampler (kind=0)
            REQUIRE(w.write_pod<uint64_t>(ds_id));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod(qiv::gfx::vk_wire::WireDescriptorImageInfo{
                samp_id, iv_id, static_cast<uint32_t>(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)}));
            // write 1: storage buffer (kind=1)
            REQUIRE(w.write_pod<uint64_t>(ds_id));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(VK_DESCRIPTOR_TYPE_STORAGE_BUFFER));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod(qiv::gfx::vk_wire::WireDescriptorBufferInfo{buf_id, 0ULL, 4096ULL}));
            // write 2: texel buffer view (kind=2)
            REQUIRE(w.write_pod<uint64_t>(ds_id));
            REQUIRE(w.write_pod<uint32_t>(2u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER));
            REQUIRE(w.write_pod<uint32_t>(2u));
            REQUIRE(w.write_pod<uint64_t>(bv_id));
            // 0 copies
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkUpdateDescriptorSets, seq++), rr).vk_result ==
                    VK_SUCCESS);
        }

        const uint64_t cb_id = w2_alloc_primary_cb(dec, seq);
        {
            qiv::vk::QivVkCmdRecorder rec;
            REQUIRE(rec.begin(VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr));
            const auto vk_ds = reinterpret_cast<VkDescriptorSet>(static_cast<uintptr_t>(ds_id));
            rec.cmd_bind_descriptor_sets(
                VK_PIPELINE_BIND_POINT_GRAPHICS,
                reinterpret_cast<VkPipelineLayout>(static_cast<uintptr_t>(pl_id)),
                0u, 1u, &vk_ds, 0u, nullptr);
            REQUIRE(rec.end());
            REQUIRE(w2_dispatch(dec, rec.build_blob_packet(cb_id, seq++), rr).vk_result == VK_SUCCESS);
        }

        w2_submit_cb(dec, seq, cb_id);
        const uint64_t submit_serial = dec.resource_table().last_sync_serial();

        auto destroy_id = [&](uint32_t op, uint64_t id) {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint64_t>(id));
            REQUIRE(w2_dispatch(dec, w.finish_packet(op, seq++), rr).vk_result == VK_SUCCESS);
        };

        // Capture native memory handles so we prove each child is destroyed before its own parent memory.
        const auto* buf_mem_entry = dec.resource_table().find_memory(buf_mem);
        const auto* img_mem_entry = dec.resource_table().find_memory(img_mem);
        REQUIRE(buf_mem_entry != nullptr);
        REQUIRE(img_mem_entry != nullptr);
        const uint64_t native_buf_mem = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(buf_mem_entry->handle));
        const uint64_t native_img_mem = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(img_mem_entry->handle));

        // 4. Destroy parents FIRST (memory, buffer, image) while children are in flight,
        //    then destroy children (sampler, buffer_view, image_view) while fence is STILL unsignaled.
        destroy_id(QIV_VK_OP_vkFreeMemory, buf_mem);
        destroy_id(QIV_VK_OP_vkFreeMemory, img_mem);
        destroy_id(QIV_VK_OP_vkDestroyBuffer, buf_id);
        destroy_id(QIV_VK_OP_vkDestroyImage, img_id);
        destroy_id(QIV_VK_OP_vkDestroySampler, samp_id);
        destroy_id(QIV_VK_OP_vkDestroyBufferView, bv_id);
        destroy_id(QIV_VK_OP_vkDestroyImageView, iv_id);

        // Nothing may be natively destroyed or freed yet, and memory quota stays charged!
        REQUIRE(state.destroy_sampler_calls.load(std::memory_order_acquire) == 0u);
        REQUIRE(state.destroy_bv_calls.load(std::memory_order_acquire) == 0u);
        REQUIRE(state.destroy_buf_calls.load(std::memory_order_acquire) == 0u);
        REQUIRE(state.destroy_iv_calls.load(std::memory_order_acquire) == 0u);
        REQUIRE(state.destroy_img_calls.load(std::memory_order_acquire) == 0u);
        REQUIRE(state.free_mem_calls.load(std::memory_order_acquire) == 0u);
        REQUIRE(reg->global_memory_bytes.load(std::memory_order_acquire) == 4096ULL + 8192ULL);

        // Signal fence and drain via next packet.
        {
            std::lock_guard lock(state.mu);
            REQUIRE_FALSE(state.submitted_fences.empty());
            state.signaled_fences.insert(state.submitted_fences.back());
        }
        REQUIRE(sync_thread.wait_for_serial(submit_serial, 2000u));
        w2_send_nop_packet(dec, seq);

        REQUIRE(state.destroy_sampler_calls.load(std::memory_order_acquire) == 1u);
        REQUIRE(state.destroy_bv_calls.load(std::memory_order_acquire) == 1u);
        REQUIRE(state.destroy_buf_calls.load(std::memory_order_acquire) == 1u);
        REQUIRE(state.destroy_iv_calls.load(std::memory_order_acquire) == 1u);
        REQUIRE(state.destroy_img_calls.load(std::memory_order_acquire) == 1u);
        REQUIRE(state.free_mem_calls.load(std::memory_order_acquire) == 2u);
        REQUIRE(reg->global_memory_bytes.load(std::memory_order_acquire) == 0ULL);
        // Verify exact child-before-parent order in native driver calls.
        const int idx_bv = state.index_of_destroy("buffer_view");
        const int idx_buf = state.index_of_destroy("buffer");
        const int idx_buf_mem = state.index_of_destroy("memory", native_buf_mem);
        const int idx_iv = state.index_of_destroy("image_view");
        const int idx_img = state.index_of_destroy("image");
        const int idx_img_mem = state.index_of_destroy("memory", native_img_mem);
        REQUIRE(idx_bv >= 0);
        REQUIRE(idx_bv < idx_buf);
        REQUIRE(idx_buf < idx_buf_mem);
        REQUIRE(idx_iv >= 0);
        REQUIRE(idx_iv < idx_img);
        REQUIRE(idx_img < idx_img_mem);

        dec.destroy_all();
    }

    // 5. Two-thread real-path test for completed_serial() lock contract:
    //    Two sessions submit concurrently through handle_queue_submit + shared queue_mutex +
    //    real VulkanSyncThread while later fences signal before earlier fences.
    {
        {
            std::lock_guard lock(state.mu);
            state.submitted_fences.clear();
            state.signaled_fences.clear();
            state.signal_all_fences = false;
        }
        qiv::gfx::VulkanWireDecoder dec_a(make_svc());
        qiv::gfx::VulkanWireDecoder dec_b(make_svc());

        uint64_t seq_a = 1ULL;
        uint64_t seq_b = 1ULL;
        const uint64_t cb_a = w2_alloc_primary_cb(dec_a, seq_a);
        const uint64_t cb_b = w2_alloc_primary_cb(dec_b, seq_b);

        auto record_empty = [&](qiv::gfx::VulkanWireDecoder& d, uint64_t& seq, uint64_t cb) {
            qiv::vk::QivVkCmdRecorder rec;
            REQUIRE(rec.begin(VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT, nullptr));
            REQUIRE(rec.end());
            std::optional<qiv::gfx::VkWireReader> rr;
            REQUIRE(w2_dispatch(d, rec.build_blob_packet(cb, seq++), rr).vk_result == VK_SUCCESS);
        };
        record_empty(dec_a, seq_a, cb_a);
        record_empty(dec_b, seq_b, cb_b);

        constexpr int kPerThread = 25;
        std::atomic<int> failures{0};
        auto worker_fn = [&](qiv::gfx::VulkanWireDecoder* d, uint64_t cb) {
            uint64_t local_seq = 100ULL;
            for (int i = 0; i < kPerThread; ++i) {
                qiv::gfx::VkWireWriter w;
                if (!w.write_pod<uint32_t>(1u) || !w.write_pod<uint64_t>(0ULL) ||
                    !w.write_pod<uint64_t>(0ULL) || !w.write_pod<uint64_t>(0ULL)) {
                    failures.fetch_add(1, std::memory_order_relaxed);
                    return;
                }
                const std::array<uint64_t, 1> cbs = {cb};
                if (!w.write_array<uint64_t>(cbs) || !w.write_pod<uint64_t>(0ULL) || !w.write_pod<uint8_t>(0u)) {
                    failures.fetch_add(1, std::memory_order_relaxed);
                    return;
                }
                std::vector<uint8_t> rep;
                if (!d->dispatch_packet(w.finish_packet(QIV_VK_OP_vkQueueSubmit, local_seq++), rep)) {
                    failures.fetch_add(1, std::memory_order_relaxed);
                    return;
                }
                QivVkReplyHeader rh{};
                if (!qiv::gfx::validate_vk_reply_header(rep.data(), rep.size(), rh) || rh.vk_result != VK_SUCCESS) {
                    failures.fetch_add(1, std::memory_order_relaxed);
                    return;
                }
            }
        };

        const uint64_t base_serial = sync_thread.completed_serial();
        std::thread t1(worker_fn, &dec_a, cb_a);
        std::thread t2(worker_fn, &dec_b, cb_b);
        t1.join();
        t2.join();
        REQUIRE(failures.load(std::memory_order_acquire) == 0);

        // Signal fences in REVERSE order: fence[last] down to fence[1], leaving fence[0] unsignaled!
        // completed_serial() MUST NOT advance past base_serial until fence[0] signals.
        uint64_t first_fence = 0ULL;
        {
            std::lock_guard lock(state.mu);
            REQUIRE(state.submitted_fences.size() == static_cast<size_t>(kPerThread * 2));
            first_fence = state.submitted_fences[0];
            for (size_t i = state.submitted_fences.size(); i-- > 1u;) {
                state.signaled_fences.insert(state.submitted_fences[i]);
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
        REQUIRE(sync_thread.completed_serial() == base_serial);

        // Now release fence[0] -> all 50 serials complete in FIFO order.
        state.signal_fence_raw(first_fence);
        const uint64_t target_serial = base_serial + static_cast<uint64_t>(kPerThread * 2);
        REQUIRE(sync_thread.wait_for_serial(target_serial, 3000u));
        REQUIRE(sync_thread.completed_serial() == target_serial);
        REQUIRE(sync_thread.ordering_violation_count() == 0ULL);

        dec_a.destroy_all();
        dec_b.destroy_all();
    }

    state.signal_all();
    sync_thread.stop();
    REQUIRE(live_handles.load(std::memory_order_acquire) == 0u);
    REQUIRE(reg->global_handles.load(std::memory_order_acquire) == 0u);
    REQUIRE(reg->global_memory_bytes.load(std::memory_order_acquire) == 0ULL);
}

TEST_CASE("S2.3 VulkanRetireQueue bounds items and drains oldest-first safely under re-entrant parent pushes",
          "[gfx][vulkan][lifetime]") {
    qiv::gfx::VulkanRetireQueue q;
    REQUIRE(q.empty());
    REQUIRE(q.oldest_serial() == 0ULL);

    std::vector<int> ran;
    REQUIRE(q.push(5ULL, [&]() { ran.push_back(5); }));
    REQUIRE(q.push(2ULL, [&]() {
        ran.push_back(2);
        // Re-entrant parent push ready at serial 2 must also drain cleanly.
        REQUIRE(q.push(2ULL, [&]() { ran.push_back(20); }));
    }));
    REQUIRE(q.push(3ULL, [&]() { ran.push_back(3); }));
    REQUIRE(q.oldest_serial() == 2ULL);

    REQUIRE(q.drain(1ULL) == 0u);
    REQUIRE(ran.empty());
    REQUIRE(q.drain(3ULL) == 3u);
    REQUIRE(ran == std::vector<int>{2, 3, 20});
    REQUIRE(q.size() == 1u);
    REQUIRE(q.oldest_serial() == 5ULL);

    q.drain_all();
    REQUIRE(q.empty());
    REQUIRE(ran == std::vector<int>{2, 3, 20, 5});

    // Bounded capacity (kMaxItems == 4096).
    for (size_t i = 0u; i < qiv::gfx::VulkanRetireQueue::kMaxItems; ++i) {
        REQUIRE(q.push(10ULL, []() {}));
    }
    REQUIRE_FALSE(q.push(10ULL, []() {}));
    q.drain_all();
    REQUIRE(q.empty());
}

TEST_CASE("S2.4 In-flight pool operations, descriptor updates, query resets, and fence resets wait until completion",
          "[gfx][vulkan][lifetime]") {
    W2MockState state{};
    g_w2_mock = &state;
    const auto mock_vk = make_w2_mock_dispatch();
    auto reg = std::make_shared<qiv::gfx::VulkanSessionRegistry>();
    std::mutex queue_mu;
    std::atomic<uint32_t> live_handles{0u};
    std::atomic<uint64_t> next_sync_serial{1ULL};

    qiv::gfx::VulkanSyncThread sync_thread(
        [&](uint64_t fence_raw, uint64_t timeout_ns) -> int32_t {
            const auto deadline = std::chrono::steady_clock::now() +
                                  std::chrono::nanoseconds(std::min<uint64_t>(timeout_ns, 5ULL * 1000ULL * 1000ULL));
            while (true) {
                {
                    std::lock_guard lock(state.mu);
                    if (state.signal_all_fences || state.signaled_fences.contains(fence_raw)) {
                        return 0; // VK_SUCCESS
                    }
                }
                if (std::chrono::steady_clock::now() >= deadline) {
                    return 2; // VK_TIMEOUT
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        },
        [&](uint64_t) {
            live_handles.fetch_sub(1u, std::memory_order_relaxed);
        });

    auto make_svc = [&]() {
        qiv::gfx::VulkanHostServices svc{};
        svc.device = reinterpret_cast<VkDevice>(static_cast<uintptr_t>(0x3001u));
        svc.queue = reinterpret_cast<VkQueue>(static_cast<uintptr_t>(0x3002u));
        svc.vk = &mock_vk;
        svc.device_local_type_index = 0u;
        svc.host_coherent_type_index = 1u;
        svc.device_local_type_mask = 1u;
        svc.host_coherent_type_mask = 2u;
        svc.memory_properties.memoryTypeCount = 2u;
        svc.memory_properties.memoryTypes[0].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
        svc.memory_properties.memoryTypes[1].propertyFlags =
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        svc.sync_thread = &sync_thread;
        svc.queue_mutex = &queue_mu;
        svc.live_vk_handles = &live_handles;
        svc.next_sync_serial = &next_sync_serial;
        svc.session_registry = reg;
        return svc;
    };

    // Helper: dispatches `pkt` on a worker thread while the latest submitted fence is unsignaled,
    // verifies `counter` does NOT increment while blocked, then signals the fence and verifies
    // `pkt` completes with VK_SUCCESS and increments `counter` by `expected_delta`.
    auto verify_waits_for_fence = [&](qiv::gfx::VulkanWireDecoder& dec,
                                      const std::vector<uint8_t>& pkt,
                                      std::atomic<uint32_t>& counter,
                                      uint32_t expected_delta = 1u) {
        const uint32_t before = counter.load(std::memory_order_acquire);
        uint64_t pending_fence = 0ULL;
        {
            std::lock_guard lock(state.mu);
            REQUIRE_FALSE(state.submitted_fences.empty());
            pending_fence = state.submitted_fences.back();
        }
        std::atomic<bool> worker_done{false};
        bool dispatched = false;
        int32_t vk_res = VK_ERROR_UNKNOWN;
        std::thread worker([&]() {
            std::vector<uint8_t> rep;
            dispatched = dec.dispatch_packet(pkt, rep);
            QivVkReplyHeader rh{};
            if (qiv::gfx::validate_vk_reply_header(rep.data(), rep.size(), rh)) {
                vk_res = rh.vk_result;
            }
            worker_done.store(true, std::memory_order_release);
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        const uint32_t while_inflight = counter.load(std::memory_order_acquire);
        const bool finished_early = worker_done.load(std::memory_order_acquire);
        state.signal_fence_raw(pending_fence);
        worker.join();

        REQUIRE_FALSE(finished_early);
        REQUIRE(while_inflight == before);
        REQUIRE(dispatched);
        REQUIRE(vk_res == VK_SUCCESS);
        REQUIRE(counter.load(std::memory_order_acquire) == before + expected_delta);
    };

    auto alloc_cb_with_pool = [&](qiv::gfx::VulkanWireDecoder& dec, uint64_t& seq,
                                  uint64_t& out_pool_id, uint64_t& out_cb_id) {
        std::optional<qiv::gfx::VkWireReader> rr;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateCommandPool, seq++), rr).vk_result ==
                    VK_SUCCESS);
            REQUIRE(rr->read_pod(out_pool_id));
        }
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint64_t>(out_pool_id));
            REQUIRE(w.write_pod<uint32_t>(VK_COMMAND_BUFFER_LEVEL_PRIMARY));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkAllocateCommandBuffers, seq++), rr).vk_result ==
                    VK_SUCCESS);
            const auto ids = rr->read_array<uint64_t>(4u);
            REQUIRE(ids.has_value());
            REQUIRE(ids->size() == 1u);
            out_cb_id = (*ids)[0];
        }
    };

    auto record_empty_cb = [&](qiv::gfx::VulkanWireDecoder& dec, uint64_t& seq,
                               uint64_t cb_id, uint32_t flags = 0u) {
        qiv::vk::QivVkCmdRecorder rec;
        REQUIRE(rec.begin(flags, nullptr));
        REQUIRE(rec.end());
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(w2_dispatch(dec, rec.build_blob_packet(cb_id, seq++), rr).vk_result == VK_SUCCESS);
    };

    // 1. Command buffer & command pool in-flight operations:
    //    begin (blob re-record), reset CB, re-submit non-simultaneous CB, free CB, reset pool, destroy pool.
    {
        qiv::gfx::VulkanWireDecoder dec(make_svc());
        uint64_t seq = 1ULL;
        uint64_t cp_id = 0ULL;
        uint64_t cb_id = 0ULL;
        alloc_cb_with_pool(dec, seq, cp_id, cb_id);

        // 1a. vkBeginCommandBuffer (QIV_CMD_BUFFER_BLOB) on in-flight CB
        record_empty_cb(dec, seq, cb_id, 0u);
        w2_submit_cb(dec, seq, cb_id);
        {
            qiv::vk::QivVkCmdRecorder rec;
            REQUIRE(rec.begin(0u, nullptr));
            REQUIRE(rec.end());
            verify_waits_for_fence(dec, rec.build_blob_packet(cb_id, seq++), state.begin_cb_calls);
        }

        // 1b. vkResetCommandBuffer on in-flight CB
        w2_submit_cb(dec, seq, cb_id);
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint64_t>(cb_id));
            REQUIRE(w.write_pod<uint32_t>(0u));
            verify_waits_for_fence(dec, w.finish_packet(QIV_VK_OP_vkResetCommandBuffer, seq++), state.reset_cb_calls);
        }

        // 1c. Re-submit of in-flight non-SIMULTANEOUS_USE_BIT CB
        record_empty_cb(dec, seq, cb_id, 0u);
        w2_submit_cb(dec, seq, cb_id);
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint64_t>(0ULL));
            REQUIRE(w.write_pod<uint64_t>(0ULL));
            REQUIRE(w.write_pod<uint64_t>(0ULL));
            const std::array<uint64_t, 1> cbs = {cb_id};
            REQUIRE(w.write_array<uint64_t>(cbs));
            REQUIRE(w.write_pod<uint64_t>(0ULL));
            REQUIRE(w.write_pod<uint8_t>(0u));
            verify_waits_for_fence(dec, w.finish_packet(QIV_VK_OP_vkQueueSubmit, seq++), state.queue_submit_calls);
        }
        // Complete the second submit too before continuing.
        {
            uint64_t last_f = 0ULL;
            {
                std::lock_guard lock(state.mu);
                last_f = state.submitted_fences.back();
            }
            state.signal_fence_raw(last_f);
            REQUIRE(sync_thread.wait_for_serial(dec.resource_table().last_sync_serial(), 2000u));
        }

        // 1d. vkFreeCommandBuffers on in-flight CB
        w2_submit_cb(dec, seq, cb_id);
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint64_t>(cp_id));
            const std::array<uint64_t, 1> cbs = {cb_id};
            REQUIRE(w.write_array<uint64_t>(cbs));
            verify_waits_for_fence(dec, w.finish_packet(QIV_VK_OP_vkFreeCommandBuffers, seq++), state.free_cb_calls);
        }

        // 1e. vkResetCommandPool on pool owning in-flight CB
        uint64_t cp2_id = 0ULL;
        uint64_t cb2_id = 0ULL;
        alloc_cb_with_pool(dec, seq, cp2_id, cb2_id);
        record_empty_cb(dec, seq, cb2_id, 0u);
        w2_submit_cb(dec, seq, cb2_id);
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint64_t>(cp2_id));
            REQUIRE(w.write_pod<uint32_t>(0u));
            verify_waits_for_fence(dec, w.finish_packet(QIV_VK_OP_vkResetCommandPool, seq++), state.reset_cp_calls);
        }

        // 1f. Conforming sequence: wait for fence first -> vkResetCommandPool completes immediately (< 50 ms)
        record_empty_cb(dec, seq, cb2_id, 0u);
        w2_submit_cb(dec, seq, cb2_id);
        {
            uint64_t last_f = 0ULL;
            {
                std::lock_guard lock(state.mu);
                last_f = state.submitted_fences.back();
            }
            state.signal_fence_raw(last_f);
            REQUIRE(sync_thread.wait_for_serial(dec.resource_table().last_sync_serial(), 2000u));
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint64_t>(cp2_id));
            REQUIRE(w.write_pod<uint32_t>(0u));
            std::optional<qiv::gfx::VkWireReader> rr;
            const auto t0 = std::chrono::steady_clock::now();
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkResetCommandPool, seq++), rr).vk_result ==
                    VK_SUCCESS);
            const auto dt_ms =
                std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
            REQUIRE(dt_ms < 50);
        }

        // 1g. vkDestroyCommandPool on pool owning in-flight CB
        record_empty_cb(dec, seq, cb2_id, 0u);
        w2_submit_cb(dec, seq, cb2_id);
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint64_t>(cp2_id));
            verify_waits_for_fence(dec, w.finish_packet(QIV_VK_OP_vkDestroyCommandPool, seq++), state.destroy_cp_calls);
        }

        dec.destroy_all();
    }

    // 2. Descriptor set updates (direct + template), free DS, reset/destroy descriptor pool,
    //    query pool reset, and fence reset on in-flight objects.
    {
        qiv::gfx::VulkanWireDecoder dec(make_svc());
        uint64_t seq = 1ULL;
        std::optional<qiv::gfx::VkWireReader> rr;

        const uint64_t buf_id = w2_create_bound_buffer(dec, seq, 4096ULL);
        uint64_t dsl_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(VK_DESCRIPTOR_TYPE_STORAGE_BUFFER));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(VK_SHADER_STAGE_COMPUTE_BIT));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateDescriptorSetLayout, seq++), rr).vk_result ==
                    VK_SUCCESS);
            REQUIRE(rr->read_pod(dsl_id));
        }
        uint64_t pl_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            const std::array<uint64_t, 1> dsls = {dsl_id};
            REQUIRE(w.write_array<uint64_t>(dsls));
            REQUIRE(w.write_pod<uint64_t>(0ULL));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreatePipelineLayout, seq++), rr).vk_result ==
                    VK_SUCCESS);
            REQUIRE(rr->read_pod(pl_id));
        }
        uint64_t dut_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_DESCRIPTOR_SET));
            REQUIRE(w.write_pod<uint64_t>(dsl_id));
            REQUIRE(w.write_pod<uint32_t>(VK_PIPELINE_BIND_POINT_COMPUTE));
            REQUIRE(w.write_pod<uint64_t>(pl_id));
            REQUIRE(w.write_pod<uint32_t>(0u));
            const std::array<qiv::gfx::vk_wire::WireDescriptorUpdateTemplateEntry, 1> ents = {{
                {0u, 0u, 1u, static_cast<uint32_t>(VK_DESCRIPTOR_TYPE_STORAGE_BUFFER)},
            }};
            REQUIRE(w.write_array<qiv::gfx::vk_wire::WireDescriptorUpdateTemplateEntry>(ents));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateDescriptorUpdateTemplate, seq++), rr).vk_result ==
                    VK_SUCCESS);
            REQUIRE(rr->read_pod(dut_id));
        }
        uint64_t dp_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT));
            REQUIRE(w.write_pod<uint32_t>(2u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            const std::array<qiv::gfx::vk_wire::WireDescriptorPoolSize, 1> ps = {{
                {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2u},
            }};
            REQUIRE(w.write_array<qiv::gfx::vk_wire::WireDescriptorPoolSize>(ps));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateDescriptorPool, seq++), rr).vk_result ==
                    VK_SUCCESS);
            REQUIRE(rr->read_pod(dp_id));
        }
        auto alloc_ds = [&]() -> uint64_t {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint64_t>(dp_id));
            const std::array<uint64_t, 1> dsls = {dsl_id};
            REQUIRE(w.write_array<uint64_t>(dsls));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkAllocateDescriptorSets, seq++), rr).vk_result ==
                    VK_SUCCESS);
            const auto ids = rr->read_array<uint64_t>(4u);
            REQUIRE(ids.has_value());
            return (*ids)[0];
        };
        const uint64_t ds_id = alloc_ds();
        uint64_t qp_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(VK_QUERY_TYPE_TIMESTAMP));
            REQUIRE(w.write_pod<uint32_t>(2u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateQueryPool, seq++), rr).vk_result == VK_SUCCESS);
            REQUIRE(rr->read_pod(qp_id));
        }
        uint64_t fence_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateFence, seq++), rr).vk_result == VK_SUCCESS);
            REQUIRE(rr->read_pod(fence_id));
        }
        uint64_t cp_id = 0ULL;
        uint64_t cb_id = 0ULL;
        alloc_cb_with_pool(dec, seq, cp_id, cb_id);

        auto record_and_submit_ds_qp = [&](uint64_t target_ds, uint64_t opt_fence_id = 0ULL) {
            qiv::vk::QivVkCmdRecorder rec;
            REQUIRE(rec.begin(0u, nullptr));
            const auto vk_ds = reinterpret_cast<VkDescriptorSet>(static_cast<uintptr_t>(target_ds));
            rec.cmd_bind_descriptor_sets(
                VK_PIPELINE_BIND_POINT_COMPUTE,
                reinterpret_cast<VkPipelineLayout>(static_cast<uintptr_t>(pl_id)),
                0u, 1u, &vk_ds, 0u, nullptr);
            rec.cmd_reset_query_pool(
                reinterpret_cast<VkQueryPool>(static_cast<uintptr_t>(qp_id)), 0u, 2u);
            rec.cmd_write_timestamp(
                VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                reinterpret_cast<VkQueryPool>(static_cast<uintptr_t>(qp_id)),
                0u);
            REQUIRE(rec.end());
            REQUIRE(w2_dispatch(dec, rec.build_blob_packet(cb_id, seq++), rr).vk_result == VK_SUCCESS);

            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint64_t>(opt_fence_id));
            REQUIRE(w.write_pod<uint64_t>(0ULL));
            REQUIRE(w.write_pod<uint64_t>(0ULL));
            const std::array<uint64_t, 1> cbs = {cb_id};
            REQUIRE(w.write_array<uint64_t>(cbs));
            REQUIRE(w.write_pod<uint64_t>(0ULL));
            REQUIRE(w.write_pod<uint8_t>(0u));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkQueueSubmit, seq++), rr).vk_result == VK_SUCCESS);
        };

        // 2a. vkUpdateDescriptorSets waits while DS is in flight
        record_and_submit_ds_qp(ds_id);
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint64_t>(ds_id));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(VK_DESCRIPTOR_TYPE_STORAGE_BUFFER));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod(qiv::gfx::vk_wire::WireDescriptorBufferInfo{buf_id, 0ULL, 4096ULL}));
            REQUIRE(w.write_pod<uint32_t>(0u));
            verify_waits_for_fence(dec, w.finish_packet(QIV_VK_OP_vkUpdateDescriptorSets, seq++), state.update_ds_calls);
        }

        // 2b. vkUpdateDescriptorSetWithTemplate waits while DS is in flight
        record_and_submit_ds_qp(ds_id);
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint64_t>(ds_id));
            REQUIRE(w.write_pod<uint64_t>(dut_id));
            REQUIRE(w.write_pod(qiv::gfx::vk_wire::WireDescriptorBufferInfo{buf_id, 0ULL, 4096ULL}));
            verify_waits_for_fence(
                dec, w.finish_packet(QIV_VK_OP_vkUpdateDescriptorSetWithTemplate, seq++), state.update_ds_tmpl_calls);
        }

        // 2c. vkResetQueryPool waits while QP is in flight
        record_and_submit_ds_qp(ds_id);
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint64_t>(qp_id));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(2u));
            verify_waits_for_fence(dec, w.finish_packet(QIV_VK_OP_vkResetQueryPool, seq++), state.reset_qp_calls);
        }

        // 2d. vkResetFences waits while fence is in flight
        record_and_submit_ds_qp(ds_id, fence_id);
        {
            qiv::gfx::VkWireWriter w;
            const std::array<uint64_t, 1> fids = {fence_id};
            REQUIRE(w.write_array<uint64_t>(fids));
            verify_waits_for_fence(dec, w.finish_packet(QIV_VK_OP_vkResetFences, seq++), state.reset_fences_calls);
        }

        // 2e. vkFreeDescriptorSets waits while DS is in flight
        record_and_submit_ds_qp(ds_id);
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint64_t>(dp_id));
            const std::array<uint64_t, 1> sets = {ds_id};
            REQUIRE(w.write_array<uint64_t>(sets));
            verify_waits_for_fence(dec, w.finish_packet(QIV_VK_OP_vkFreeDescriptorSets, seq++), state.free_ds_calls);
        }

        // 2f. vkResetDescriptorPool waits while a set in the pool is in flight
        const uint64_t ds2_id = alloc_ds();
        record_and_submit_ds_qp(ds2_id);
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint64_t>(dp_id));
            REQUIRE(w.write_pod<uint32_t>(0u));
            verify_waits_for_fence(dec, w.finish_packet(QIV_VK_OP_vkResetDescriptorPool, seq++), state.reset_dp_calls);
        }

        // 2g. vkDestroyDescriptorPool waits while a set in the pool is in flight
        const uint64_t ds3_id = alloc_ds();
        record_and_submit_ds_qp(ds3_id);
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint64_t>(dp_id));
            verify_waits_for_fence(dec, w.finish_packet(QIV_VK_OP_vkDestroyDescriptorPool, seq++), state.destroy_dp_calls);
        }

        dec.destroy_all();
    }

    // 3. Timeout on an unsignaled in-flight pool operation poisons session & leaves native objects untouched.
    {
        qiv::gfx::VulkanWireDecoder dec(make_svc());
        uint64_t seq = 1ULL;
        uint64_t cp_id = 0ULL;
        uint64_t cb_id = 0ULL;
        alloc_cb_with_pool(dec, seq, cp_id, cb_id);
        record_empty_cb(dec, seq, cb_id, 0u);
        w2_submit_cb(dec, seq, cb_id);

        const uint32_t reset_before = state.reset_cp_calls.load(std::memory_order_acquire);
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(cp_id));
        REQUIRE(w.write_pod<uint32_t>(0u));
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto rh = w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkResetCommandPool, seq++), rr);
        REQUIRE(rh.vk_result == VK_ERROR_DEVICE_LOST);
        REQUIRE(dec.session_poisoned());
        REQUIRE(state.reset_cp_calls.load(std::memory_order_acquire) == reset_before);

        state.signal_all();
        dec.destroy_all();
    }

    state.signal_all();
    sync_thread.stop();
    REQUIRE(live_handles.load(std::memory_order_acquire) == 0u);
    REQUIRE(reg->global_handles.load(std::memory_order_acquire) == 0u);
}

namespace {

std::vector<uint32_t> w2_minimal_compute_spirv() {
    return {
        0x07230203u, 0x00010000u, 0x00000000u, 5u, 0u,
        (2u << 16) | 17u, 1u,
        (3u << 16) | 14u, 0u, 1u,
        (5u << 16) | 15u, 5u, 4u, 0x6E69616Du, 0x00000000u,
        (6u << 16) | 16u, 4u, 17u, 1u, 1u, 1u,
        (2u << 16) | 19u, 1u,
        (3u << 16) | 33u, 2u, 1u,
        (5u << 16) | 54u, 1u, 4u, 0u, 2u,
        (2u << 16) | 248u, 3u,
        (1u << 16) | 253u,
        (1u << 16) | 56u,
    };
}

std::vector<uint32_t> w2_minimal_vertex_spirv() {
    return {
        0x07230203u, 0x00010000u, 0x00000000u, 5u, 0u,
        (2u << 16) | 17u, 1u,
        (3u << 16) | 14u, 0u, 1u,
        (5u << 16) | 15u, 0u, 4u, 0x6E69616Du, 0x00000000u,
        (2u << 16) | 19u, 1u,
        (3u << 16) | 33u, 2u, 1u,
        (5u << 16) | 54u, 1u, 4u, 0u, 2u,
        (2u << 16) | 248u, 3u,
        (1u << 16) | 253u,
        (1u << 16) | 56u,
    };
}

std::vector<uint32_t> w2_minimal_fragment_spirv() {
    return {
        0x07230203u, 0x00010000u, 0x00000000u, 5u, 0u,
        (2u << 16) | 17u, 1u,
        (3u << 16) | 14u, 0u, 1u,
        (5u << 16) | 15u, 4u, 4u, 0x6E69616Du, 0x00000000u,
        (3u << 16) | 16u, 4u, 7u,
        (2u << 16) | 19u, 1u,
        (3u << 16) | 33u, 2u, 1u,
        (5u << 16) | 54u, 1u, 4u, 0u, 2u,
        (2u << 16) | 248u, 3u,
        (1u << 16) | 253u,
        (1u << 16) | 56u,
    };
}

struct DrawStateFixture {
    uint64_t rp_id = 0ULL;
    uint64_t fb_id = 0ULL;
    uint64_t pl_id = 0ULL;
    uint64_t vs_id = 0ULL;
    uint64_t fs_id = 0ULL;
    uint64_t cs_id = 0ULL;
    uint64_t gpipe_novb_id = 0ULL;
    uint64_t gpipe_vb01_id = 0ULL;
    uint64_t cpipe_id = 0ULL;
    uint64_t cp_id = 0ULL;
    uint64_t cb_id = 0ULL;
    uint64_t sec_cb_id = 0ULL;
    uint64_t vbuf_id = 0ULL;
    uint64_t ibuf_id = 0ULL; // 16 bytes -> 8 uint16 indices or 4 uint32 indices
};

uint64_t w2_create_shader_mod(
    qiv::gfx::VulkanWireDecoder& dec, uint64_t& seq, const std::vector<uint32_t>& words) {
    std::optional<qiv::gfx::VkWireReader> rr;
    qiv::gfx::VkWireWriter w;
    REQUIRE(w.write_pod<uint32_t>(0u));
    REQUIRE(w.write_bytes(reinterpret_cast<const uint8_t*>(words.data()), words.size() * sizeof(uint32_t)));
    REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateShaderModule, seq++), rr).vk_result == VK_SUCCESS);
    uint64_t id = 0ULL;
    REQUIRE(rr->read_pod(id));
    return id;
}

uint64_t w2_create_graphics_pipe(
    qiv::gfx::VulkanWireDecoder& dec,
    uint64_t& seq,
    uint64_t vs_id,
    uint64_t fs_id,
    uint64_t pl_id,
    uint64_t rp_id,
    const std::vector<qiv::gfx::vk_wire::WireVertexInputBinding>& vb_bindings,
    const std::vector<qiv::gfx::vk_wire::WireVertexInputAttribute>& vb_attrs,
    uint32_t subpass = 0u) {
    std::optional<qiv::gfx::VkWireReader> rr;
    qiv::gfx::VkWireWriter w;
    REQUIRE(w.write_pod<uint64_t>(0ULL)); // cache
    REQUIRE(w.write_pod<uint32_t>(1u));   // count
    REQUIRE(w.write_pod<uint32_t>(0u));   // flags
    REQUIRE(w.write_pod<uint32_t>(2u));   // stages: VS + FS
    // Stage 0: VS
    REQUIRE(w.write_pod<uint32_t>(0u));
    REQUIRE(w.write_pod<uint32_t>(VK_SHADER_STAGE_VERTEX_BIT));
    REQUIRE(w.write_pod<uint64_t>(vs_id));
    REQUIRE(w.write_string("main"));
    REQUIRE(w.write_pod<uint32_t>(0u));
    // Stage 1: FS
    REQUIRE(w.write_pod<uint32_t>(0u));
    REQUIRE(w.write_pod<uint32_t>(VK_SHADER_STAGE_FRAGMENT_BIT));
    REQUIRE(w.write_pod<uint64_t>(fs_id));
    REQUIRE(w.write_string("main"));
    REQUIRE(w.write_pod<uint32_t>(0u));
    // VertexInput
    REQUIRE(w.write_pod<uint8_t>(1u));
    REQUIRE(w.write_pod<uint32_t>(0u));
    REQUIRE(w.write_array<qiv::gfx::vk_wire::WireVertexInputBinding>(vb_bindings));
    REQUIRE(w.write_array<qiv::gfx::vk_wire::WireVertexInputAttribute>(vb_attrs));
    // InputAssembly
    REQUIRE(w.write_pod<uint8_t>(1u));
    REQUIRE(w.write_pod<uint32_t>(0u));
    REQUIRE(w.write_pod<uint32_t>(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST));
    REQUIRE(w.write_pod<uint32_t>(0u));
    // Tessellation (absent)
    REQUIRE(w.write_pod<uint8_t>(0u));
    // Viewport (1x1..64x64)
    REQUIRE(w.write_pod<uint8_t>(1u));
    REQUIRE(w.write_pod<uint32_t>(0u));
    REQUIRE(w.write_pod<uint32_t>(1u));
    const qiv::gfx::vk_wire::WireViewport vp{0.0f, 0.0f, 64.0f, 64.0f, 0.0f, 1.0f};
    REQUIRE(w.write_array(&vp, 1u));
    REQUIRE(w.write_pod<uint32_t>(1u));
    const qiv::gfx::vk_wire::WireRect2D sc{0, 0, 64u, 64u};
    REQUIRE(w.write_array(&sc, 1u));
    // Rasterization
    REQUIRE(w.write_pod<uint8_t>(1u));
    REQUIRE(w.write_pod<uint32_t>(0u)); // flags
    REQUIRE(w.write_pod<uint32_t>(0u)); // depthClampEnable
    REQUIRE(w.write_pod<uint32_t>(0u)); // rasterizerDiscardEnable
    REQUIRE(w.write_pod<uint32_t>(VK_POLYGON_MODE_FILL));
    REQUIRE(w.write_pod<uint32_t>(VK_CULL_MODE_NONE));
    REQUIRE(w.write_pod<uint32_t>(VK_FRONT_FACE_COUNTER_CLOCKWISE));
    REQUIRE(w.write_pod<uint32_t>(0u)); // depthBiasEnable
    REQUIRE(w.write_pod<float>(0.0f));
    REQUIRE(w.write_pod<float>(0.0f));
    REQUIRE(w.write_pod<float>(0.0f));
    REQUIRE(w.write_pod<float>(1.0f));  // lineWidth
    // Multisample
    REQUIRE(w.write_pod<uint8_t>(1u));
    REQUIRE(w.write_pod<uint32_t>(0u));
    REQUIRE(w.write_pod<uint32_t>(VK_SAMPLE_COUNT_1_BIT));
    REQUIRE(w.write_pod<uint32_t>(0u));
    REQUIRE(w.write_pod<float>(0.0f));
    REQUIRE(w.write_pod<uint32_t>(0u));
    REQUIRE(w.write_pod<uint32_t>(0u));
    REQUIRE(w.write_array<uint32_t>(nullptr, 0u));
    // DepthStencil, ColorBlend, DynamicState (absent)
    REQUIRE(w.write_pod<uint8_t>(0u));
    REQUIRE(w.write_pod<uint8_t>(0u));
    REQUIRE(w.write_pod<uint8_t>(0u));
    // layout, rp, subpass, base_pipe, base_idx, has_ren_info
    REQUIRE(w.write_pod<uint64_t>(pl_id));
    REQUIRE(w.write_pod<uint64_t>(rp_id));
    REQUIRE(w.write_pod<uint32_t>(subpass));
    REQUIRE(w.write_pod<uint64_t>(0ULL));
    REQUIRE(w.write_pod<int32_t>(-1));
    REQUIRE(w.write_pod<uint8_t>(0u));
    REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateGraphicsPipelines, seq++), rr).vk_result == VK_SUCCESS);
    const auto ids = rr->read_array<uint64_t>(4u);
    REQUIRE(ids.has_value());
    REQUIRE(ids->size() == 1u);
    return (*ids)[0];
}

DrawStateFixture w2_setup_draw_state_fixture(qiv::gfx::VulkanWireDecoder& dec, uint64_t& seq) {
    DrawStateFixture fx{};
    std::optional<qiv::gfx::VkWireReader> rr;

    // Render pass (0 attachments, 1 graphics subpass)
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_array<qiv::gfx::vk_wire::WireAttachmentDescription>(nullptr, 0u));
        REQUIRE(w.write_pod<uint32_t>(1u)); // 1 subpass
        REQUIRE(w.write_pod<uint32_t>(0u)); // sp_flags
        REQUIRE(w.write_pod<uint32_t>(VK_PIPELINE_BIND_POINT_GRAPHICS));
        REQUIRE(w.write_array<qiv::gfx::vk_wire::WireAttachmentRef>(nullptr, 0u));
        REQUIRE(w.write_array<qiv::gfx::vk_wire::WireAttachmentRef>(nullptr, 0u));
        REQUIRE(w.write_array<qiv::gfx::vk_wire::WireAttachmentRef>(nullptr, 0u));
        REQUIRE(w.write_pod<uint32_t>(0u)); // has_ds
        REQUIRE(w.write_pod(qiv::gfx::vk_wire::WireAttachmentRef{VK_ATTACHMENT_UNUSED, 0u}));
        REQUIRE(w.write_array<uint32_t>(nullptr, 0u)); // preserve
        REQUIRE(w.write_array<qiv::gfx::vk_wire::WireSubpassDependency>(nullptr, 0u));
        REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateRenderPass, seq++), rr).vk_result == VK_SUCCESS);
        REQUIRE(rr->read_pod(fx.rp_id));
    }
    // Framebuffer (64x64, 0 attachments)
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint64_t>(fx.rp_id));
        REQUIRE(w.write_pod<uint32_t>(64u));
        REQUIRE(w.write_pod<uint32_t>(64u));
        REQUIRE(w.write_pod<uint32_t>(1u));
        REQUIRE(w.write_array<uint64_t>(nullptr, 0u));
        REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateFramebuffer, seq++), rr).vk_result == VK_SUCCESS);
        REQUIRE(rr->read_pod(fx.fb_id));
    }
    // Empty pipeline layout
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_array<uint64_t>(nullptr, 0u));
        REQUIRE(w.write_array<qiv::gfx::vk_wire::WirePushConstantRange>(nullptr, 0u));
        REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreatePipelineLayout, seq++), rr).vk_result == VK_SUCCESS);
        REQUIRE(rr->read_pod(fx.pl_id));
    }
    fx.vs_id = w2_create_shader_mod(dec, seq, w2_minimal_vertex_spirv());
    fx.fs_id = w2_create_shader_mod(dec, seq, w2_minimal_fragment_spirv());
    fx.cs_id = w2_create_shader_mod(dec, seq, w2_minimal_compute_spirv());

    fx.gpipe_novb_id = w2_create_graphics_pipe(dec, seq, fx.vs_id, fx.fs_id, fx.pl_id, fx.rp_id, {}, {});
    fx.gpipe_vb01_id = w2_create_graphics_pipe(
        dec, seq, fx.vs_id, fx.fs_id, fx.pl_id, fx.rp_id,
        {{0u, 16u, VK_VERTEX_INPUT_RATE_VERTEX}, {1u, 16u, VK_VERTEX_INPUT_RATE_VERTEX}},
        {{0u, 0u, VK_FORMAT_R32G32B32A32_SFLOAT, 0u}, {1u, 1u, VK_FORMAT_R32G32B32A32_SFLOAT, 0u}});
    // Compute pipeline
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        REQUIRE(w.write_pod<uint32_t>(1u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(VK_SHADER_STAGE_COMPUTE_BIT));
        REQUIRE(w.write_pod<uint64_t>(fx.cs_id));
        REQUIRE(w.write_string("main"));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint64_t>(fx.pl_id));
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        REQUIRE(w.write_pod<int32_t>(-1));
        REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateComputePipelines, seq++), rr).vk_result ==
                VK_SUCCESS);
        const auto ids = rr->read_array<uint64_t>(4u);
        REQUIRE(ids.has_value());
        fx.cpipe_id = (*ids)[0];
    }
    // Command pool + 1 primary CB + 1 secondary CB
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateCommandPool, seq++), rr).vk_result == VK_SUCCESS);
        REQUIRE(rr->read_pod(fx.cp_id));
    }
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(fx.cp_id));
        REQUIRE(w.write_pod<uint32_t>(VK_COMMAND_BUFFER_LEVEL_PRIMARY));
        REQUIRE(w.write_pod<uint32_t>(1u));
        REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkAllocateCommandBuffers, seq++), rr).vk_result ==
                VK_SUCCESS);
        const auto ids = rr->read_array<uint64_t>(4u);
        REQUIRE(ids.has_value());
        fx.cb_id = (*ids)[0];
    }
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(fx.cp_id));
        REQUIRE(w.write_pod<uint32_t>(VK_COMMAND_BUFFER_LEVEL_SECONDARY));
        REQUIRE(w.write_pod<uint32_t>(1u));
        REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkAllocateCommandBuffers, seq++), rr).vk_result ==
                VK_SUCCESS);
        const auto ids = rr->read_array<uint64_t>(4u);
        REQUIRE(ids.has_value());
        fx.sec_cb_id = (*ids)[0];
    }
    fx.vbuf_id = w2_create_bound_buffer(dec, seq, 256ULL);
    fx.ibuf_id = w2_create_bound_buffer(dec, seq, 16ULL);
    return fx;
}

} // namespace

TEST_CASE("S2.5 Commit 1 Draw-time record state rejects invalid draws and dispatches",
          "[gfx][vulkan][drawstate]") {
    W2MockState state{};
    g_w2_mock = &state;
    const auto mock_vk = make_w2_mock_dispatch();
    auto reg = std::make_shared<qiv::gfx::VulkanSessionRegistry>();
    std::atomic<uint32_t> live_handles{0u};

    auto make_svc = [&]() {
        qiv::gfx::VulkanHostServices svc{};
        svc.device = reinterpret_cast<VkDevice>(static_cast<uintptr_t>(0x4001u));
        svc.queue = reinterpret_cast<VkQueue>(static_cast<uintptr_t>(0x4002u));
        svc.vk = &mock_vk;
        svc.device_local_type_index = 0u;
        svc.host_coherent_type_index = 1u;
        svc.device_local_type_mask = 1u;
        svc.host_coherent_type_mask = 2u;
        svc.memory_properties.memoryTypeCount = 2u;
        svc.memory_properties.memoryTypes[0].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
        svc.memory_properties.memoryTypes[1].propertyFlags =
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        svc.live_vk_handles = &live_handles;
        svc.session_registry = reg;
        svc.host_caps.api_version = VK_API_VERSION_1_2;
        svc.host_caps.max_vertex_input_bindings = 32u;
        svc.dynamic_rendering_enabled = true;
        return svc;
    };

    auto begin_rp = [](qiv::vk::QivVkCmdRecorder& rec, const DrawStateFixture& fx, VkSubpassContents contents) {
        VkRenderPassBeginInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        bi.renderPass = reinterpret_cast<VkRenderPass>(static_cast<uintptr_t>(fx.rp_id));
        bi.framebuffer = reinterpret_cast<VkFramebuffer>(static_cast<uintptr_t>(fx.fb_id));
        bi.renderArea = {{0, 0}, {64u, 64u}};
        rec.cmd_begin_render_pass(&bi, contents);
    };

    auto expect_refused = [&](auto&& record_fn) {
        qiv::gfx::VulkanWireDecoder dec(make_svc());
        uint64_t seq = 1ULL;
        const auto fx = w2_setup_draw_state_fixture(dec, seq);
        const uint32_t draws_before = state.cmd_draw_calls.load(std::memory_order_acquire);
        const uint32_t indexed_before = state.cmd_draw_indexed_calls.load(std::memory_order_acquire);
        const uint32_t disp_before = state.cmd_dispatch_calls.load(std::memory_order_acquire);

        qiv::vk::QivVkCmdRecorder rec;
        record_fn(dec, seq, fx, rec);
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto rh = w2_dispatch(dec, rec.build_blob_packet(fx.cb_id, seq++), rr);
        REQUIRE(rh.vk_result == VK_ERROR_INITIALIZATION_FAILED);
        REQUIRE(dec.session_poisoned());
        REQUIRE(state.cmd_draw_calls.load(std::memory_order_acquire) == draws_before);
        REQUIRE(state.cmd_draw_indexed_calls.load(std::memory_order_acquire) == indexed_before);
        REQUIRE(state.cmd_dispatch_calls.load(std::memory_order_acquire) == disp_before);
        dec.destroy_all();
    };

    // 1. Draw with no graphics pipeline bound
    expect_refused([&](auto&, uint64_t&, const DrawStateFixture& fx, qiv::vk::QivVkCmdRecorder& rec) {
        REQUIRE(rec.begin(0u, nullptr));
        begin_rp(rec, fx, VK_SUBPASS_CONTENTS_INLINE);
        rec.cmd_draw(3u, 1u, 0u, 0u);
        rec.cmd_end_render_pass();
        REQUIRE(rec.end());
    });

    // 2. Draw outside a render pass
    expect_refused([&](auto&, uint64_t&, const DrawStateFixture& fx, qiv::vk::QivVkCmdRecorder& rec) {
        REQUIRE(rec.begin(0u, nullptr));
        rec.cmd_bind_pipeline(
            VK_PIPELINE_BIND_POINT_GRAPHICS, reinterpret_cast<VkPipeline>(static_cast<uintptr_t>(fx.gpipe_novb_id)));
        rec.cmd_draw(3u, 1u, 0u, 0u);
        REQUIRE(rec.end());
    });

    // 3. Draw inside a subpass whose contents are SECONDARY_COMMAND_BUFFERS
    expect_refused([&](auto&, uint64_t&, const DrawStateFixture& fx, qiv::vk::QivVkCmdRecorder& rec) {
        REQUIRE(rec.begin(0u, nullptr));
        begin_rp(rec, fx, VK_SUBPASS_CONTENTS_SECONDARY_COMMAND_BUFFERS);
        rec.cmd_bind_pipeline(
            VK_PIPELINE_BIND_POINT_GRAPHICS, reinterpret_cast<VkPipeline>(static_cast<uintptr_t>(fx.gpipe_novb_id)));
        rec.cmd_draw(3u, 1u, 0u, 0u);
        rec.cmd_end_render_pass();
        REQUIRE(rec.end());
    });

    // 4. Indexed draw with no index buffer bound
    expect_refused([&](auto&, uint64_t&, const DrawStateFixture& fx, qiv::vk::QivVkCmdRecorder& rec) {
        REQUIRE(rec.begin(0u, nullptr));
        begin_rp(rec, fx, VK_SUBPASS_CONTENTS_INLINE);
        rec.cmd_bind_pipeline(
            VK_PIPELINE_BIND_POINT_GRAPHICS, reinterpret_cast<VkPipeline>(static_cast<uintptr_t>(fx.gpipe_novb_id)));
        rec.cmd_draw_indexed(3u, 1u, 0u, 0, 0u);
        rec.cmd_end_render_pass();
        REQUIRE(rec.end());
    });

    // 5. Indexed draw past the end of the index buffer (ibuf = 16 bytes, offset 4 -> 12 bytes = 6 uint16; 4+3=7 > 6)
    expect_refused([&](auto&, uint64_t&, const DrawStateFixture& fx, qiv::vk::QivVkCmdRecorder& rec) {
        REQUIRE(rec.begin(0u, nullptr));
        begin_rp(rec, fx, VK_SUBPASS_CONTENTS_INLINE);
        rec.cmd_bind_pipeline(
            VK_PIPELINE_BIND_POINT_GRAPHICS, reinterpret_cast<VkPipeline>(static_cast<uintptr_t>(fx.gpipe_novb_id)));
        rec.cmd_bind_index_buffer(
            reinterpret_cast<VkBuffer>(static_cast<uintptr_t>(fx.ibuf_id)), 4ULL, VK_INDEX_TYPE_UINT16);
        rec.cmd_draw_indexed(3u, 1u, 4u, 0, 0u);
        rec.cmd_end_render_pass();
        REQUIRE(rec.end());
    });

    // 6. Draw with a vertex binding the pipeline needs (binding 1) not bound
    expect_refused([&](auto&, uint64_t&, const DrawStateFixture& fx, qiv::vk::QivVkCmdRecorder& rec) {
        REQUIRE(rec.begin(0u, nullptr));
        begin_rp(rec, fx, VK_SUBPASS_CONTENTS_INLINE);
        rec.cmd_bind_pipeline(
            VK_PIPELINE_BIND_POINT_GRAPHICS, reinterpret_cast<VkPipeline>(static_cast<uintptr_t>(fx.gpipe_vb01_id)));
        const VkBuffer vb = reinterpret_cast<VkBuffer>(static_cast<uintptr_t>(fx.vbuf_id));
        const VkDeviceSize off = 0ULL;
        rec.cmd_bind_vertex_buffers(0u, 1u, &vb, &off); // binds only 0, missing 1
        rec.cmd_draw(3u, 1u, 0u, 0u);
        rec.cmd_end_render_pass();
        REQUIRE(rec.end());
    });

    // 7. Dispatch inside a render pass
    expect_refused([&](auto&, uint64_t&, const DrawStateFixture& fx, qiv::vk::QivVkCmdRecorder& rec) {
        REQUIRE(rec.begin(0u, nullptr));
        begin_rp(rec, fx, VK_SUBPASS_CONTENTS_INLINE);
        rec.cmd_bind_pipeline(
            VK_PIPELINE_BIND_POINT_COMPUTE, reinterpret_cast<VkPipeline>(static_cast<uintptr_t>(fx.cpipe_id)));
        rec.cmd_dispatch(1u, 1u, 1u);
        rec.cmd_end_render_pass();
        REQUIRE(rec.end());
    });

    // 8. Dispatch with no compute pipeline bound
    expect_refused([&](auto&, uint64_t&, const DrawStateFixture&, qiv::vk::QivVkCmdRecorder& rec) {
        REQUIRE(rec.begin(0u, nullptr));
        rec.cmd_dispatch(1u, 1u, 1u);
        REQUIRE(rec.end());
    });

    // 9. Draw after vkCmdExecuteCommands with no rebind (outside RP -> execute empty secondary -> begin RP?
    //    No: bind pipeline BEFORE execute_commands outside RP, then begin RP and draw without rebinding;
    //    even simpler: bind pipeline, execute empty secondary CB outside RP, then enter RP and draw without rebind!)
    expect_refused([&](qiv::gfx::VulkanWireDecoder& dec, uint64_t& seq, const DrawStateFixture& fx,
                       qiv::vk::QivVkCmdRecorder& rec) {
        qiv::vk::QivVkCmdRecorder srec;
        VkCommandBufferInheritanceInfo inh{};
        inh.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO;
        REQUIRE(srec.begin(0u, &inh));
        REQUIRE(srec.end());
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(w2_dispatch(dec, srec.build_blob_packet(fx.sec_cb_id, seq++), rr).vk_result == VK_SUCCESS);

        REQUIRE(rec.begin(0u, nullptr));
        rec.cmd_bind_pipeline(
            VK_PIPELINE_BIND_POINT_GRAPHICS, reinterpret_cast<VkPipeline>(static_cast<uintptr_t>(fx.gpipe_novb_id)));
        const VkCommandBuffer sh = reinterpret_cast<VkCommandBuffer>(static_cast<uintptr_t>(fx.sec_cb_id));
        rec.cmd_execute_commands(1u, &sh); // invalidates bound pipeline state on primary CB
        begin_rp(rec, fx, VK_SUBPASS_CONTENTS_INLINE);
        rec.cmd_draw(3u, 1u, 0u, 0u);
        rec.cmd_end_render_pass();
        REQUIRE(rec.end());
    });

    // 10. Positive controls: valid indexed draw (all vertex bindings + in-bounds index buffer),
    //     secondary CB with RENDER_PASS_CONTINUE_BIT, and valid compute dispatch outside RP.
    {
        qiv::gfx::VulkanWireDecoder dec(make_svc());
        uint64_t seq = 1ULL;
        const auto fx = w2_setup_draw_state_fixture(dec, seq);
        std::optional<qiv::gfx::VkWireReader> rr;

        // 10a. Secondary CB with RENDER_PASS_CONTINUE_BIT draws cleanly inside inherited RP
        {
            qiv::vk::QivVkCmdRecorder srec;
            VkCommandBufferInheritanceInfo inh{};
            inh.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO;
            inh.renderPass = reinterpret_cast<VkRenderPass>(static_cast<uintptr_t>(fx.rp_id));
            inh.framebuffer = reinterpret_cast<VkFramebuffer>(static_cast<uintptr_t>(fx.fb_id));
            REQUIRE(srec.begin(VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT, &inh));
            srec.cmd_bind_pipeline(
                VK_PIPELINE_BIND_POINT_GRAPHICS,
                reinterpret_cast<VkPipeline>(static_cast<uintptr_t>(fx.gpipe_novb_id)));
            srec.cmd_draw(3u, 1u, 0u, 0u);
            REQUIRE(srec.end());
            REQUIRE(w2_dispatch(dec, srec.build_blob_packet(fx.sec_cb_id, seq++), rr).vk_result == VK_SUCCESS);
        }

        // 10b. Primary CB: valid indexed draw (6 uint16 indices at offset 4 in 16B buffer) + valid compute dispatch
        {
            qiv::vk::QivVkCmdRecorder rec;
            REQUIRE(rec.begin(0u, nullptr));
            begin_rp(rec, fx, VK_SUBPASS_CONTENTS_INLINE);
            rec.cmd_bind_pipeline(
                VK_PIPELINE_BIND_POINT_GRAPHICS,
                reinterpret_cast<VkPipeline>(static_cast<uintptr_t>(fx.gpipe_vb01_id)));
            const std::array<VkBuffer, 2> vbs = {
                reinterpret_cast<VkBuffer>(static_cast<uintptr_t>(fx.vbuf_id)),
                reinterpret_cast<VkBuffer>(static_cast<uintptr_t>(fx.vbuf_id)),
            };
            const std::array<VkDeviceSize, 2> offs = {0ULL, 64ULL};
            rec.cmd_bind_vertex_buffers(0u, 2u, vbs.data(), offs.data());
            rec.cmd_bind_index_buffer(
                reinterpret_cast<VkBuffer>(static_cast<uintptr_t>(fx.ibuf_id)), 4ULL, VK_INDEX_TYPE_UINT16);
            rec.cmd_draw_indexed(6u, 1u, 0u, 0, 0u);
            rec.cmd_end_render_pass();

            rec.cmd_bind_pipeline(
                VK_PIPELINE_BIND_POINT_COMPUTE,
                reinterpret_cast<VkPipeline>(static_cast<uintptr_t>(fx.cpipe_id)));
            rec.cmd_dispatch(4u, 1u, 1u);
            REQUIRE(rec.end());
            REQUIRE(w2_dispatch(dec, rec.build_blob_packet(fx.cb_id, seq++), rr).vk_result == VK_SUCCESS);
        }

        dec.destroy_all();
    }

    REQUIRE(live_handles.load(std::memory_order_acquire) == 0u);
    REQUIRE(reg->global_handles.load(std::memory_order_acquire) == 0u);
}

TEST_CASE("S2.5 Commit 2 Push constant ranges are checked word-by-word against PipelineLayoutEntry",
          "[gfx][vulkan][drawstate]") {
    W2MockState state{};
    g_w2_mock = &state;
    const auto mock_vk = make_w2_mock_dispatch();
    auto reg = std::make_shared<qiv::gfx::VulkanSessionRegistry>();
    std::atomic<uint32_t> live_handles{0u};

    auto make_svc = [&]() {
        qiv::gfx::VulkanHostServices svc{};
        svc.device = reinterpret_cast<VkDevice>(static_cast<uintptr_t>(0x4101u));
        svc.queue = reinterpret_cast<VkQueue>(static_cast<uintptr_t>(0x4102u));
        svc.vk = &mock_vk;
        svc.live_vk_handles = &live_handles;
        svc.session_registry = reg;
        svc.host_caps.api_version = VK_API_VERSION_1_2;
        svc.host_caps.max_push_constants_size = 128u;
        return svc;
    };

    auto run_push_case = [&](uint32_t stage_flags, uint32_t offset, uint32_t byte_size, bool expect_ok) {
        qiv::gfx::VulkanWireDecoder dec(make_svc());
        uint64_t seq = 1ULL;
        std::optional<qiv::gfx::VkWireReader> rr;

        // Pipeline layout: [0,16) VERTEX_BIT, [8,24) FRAGMENT_BIT -> overlap [8,16) has VERTEX|FRAGMENT.
        uint64_t pl_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_array<uint64_t>(nullptr, 0u));
            const std::array<qiv::gfx::vk_wire::WirePushConstantRange, 2> ranges = {{
                {static_cast<uint32_t>(VK_SHADER_STAGE_VERTEX_BIT), 0u, 16u},
                {static_cast<uint32_t>(VK_SHADER_STAGE_FRAGMENT_BIT), 8u, 16u},
            }};
            REQUIRE(w.write_array<qiv::gfx::vk_wire::WirePushConstantRange>(ranges));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreatePipelineLayout, seq++), rr).vk_result ==
                    VK_SUCCESS);
            REQUIRE(rr->read_pod(pl_id));
        }
        const uint64_t cb_id = w2_alloc_primary_cb(dec, seq);

        const uint32_t calls_before = state.cmd_push_constants_calls.load(std::memory_order_acquire);
        std::vector<uint8_t> data(byte_size, 0xABu);
        std::vector<uint8_t> blob_pkt;
        if (byte_size == 0u) {
            // Craft raw wire blob so size == 0 reaches the host decoder (QivVkCmdRecorder skips size == 0).
            qiv::gfx::VkWireWriter cmd(false);
            REQUIRE(cmd.write_pod<uint32_t>(QIV_VK_OP_vkCmdPushConstants));
            REQUIRE(cmd.write_pod<uint64_t>(pl_id));
            REQUIRE(cmd.write_pod<uint32_t>(stage_flags));
            REQUIRE(cmd.write_pod<uint32_t>(offset));
            REQUIRE(cmd.write_bytes(nullptr, 0u));
            const auto cmd_bytes = cmd.take_raw();
            qiv::gfx::VkWireWriter pkt;
            REQUIRE(pkt.write_pod<uint64_t>(cb_id));
            REQUIRE(pkt.write_pod<uint32_t>(0u)); // begin_flags
            REQUIRE(pkt.write_pod<uint32_t>(0u)); // has_inheritance
            REQUIRE(pkt.write_pod<uint32_t>(1u)); // cmd_count
            REQUIRE(pkt.write_bytes(cmd_bytes));
            blob_pkt = pkt.finish_packet(QIV_VK_OP_QIV_CMD_BUFFER_BLOB, seq++);
        } else {
            qiv::vk::QivVkCmdRecorder rec;
            REQUIRE(rec.begin(0u, nullptr));
            rec.cmd_push_constants(
                reinterpret_cast<VkPipelineLayout>(static_cast<uintptr_t>(pl_id)),
                static_cast<VkShaderStageFlags>(stage_flags),
                offset,
                byte_size,
                data.data());
            REQUIRE(rec.end());
            blob_pkt = rec.build_blob_packet(cb_id, seq++);
        }

        const auto rh = w2_dispatch(dec, blob_pkt, rr);
        if (expect_ok) {
            REQUIRE(rh.vk_result == VK_SUCCESS);
            REQUIRE_FALSE(dec.session_poisoned());
            REQUIRE(state.cmd_push_constants_calls.load(std::memory_order_acquire) == calls_before + 1u);
        } else {
            REQUIRE(rh.vk_result == VK_ERROR_INITIALIZATION_FAILED);
            REQUIRE(dec.session_poisoned());
            REQUIRE(state.cmd_push_constants_calls.load(std::memory_order_acquire) == calls_before);
        }
        dec.destroy_all();
    };

    // Valid pushes
    run_push_case(VK_SHADER_STAGE_VERTEX_BIT, 0u, 8u, true);
    run_push_case(VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 8u, 8u, true);
    run_push_case(VK_SHADER_STAGE_FRAGMENT_BIT, 16u, 8u, true);

    // Invalid pushes
    run_push_case(VK_SHADER_STAGE_VERTEX_BIT, 0u, 0u, false); // size == 0
    run_push_case(VK_SHADER_STAGE_VERTEX_BIT, 2u, 4u, false); // misaligned offset
    run_push_case(VK_SHADER_STAGE_VERTEX_BIT, 0u, 6u, false); // misaligned size
    run_push_case(0u, 0u, 4u, false);                         // empty stageFlags
    run_push_case(VK_SHADER_STAGE_FRAGMENT_BIT, 20u, 8u, false); // past end of range
    run_push_case(VK_SHADER_STAGE_VERTEX_BIT, 8u, 4u, false);    // missing FRAGMENT on overlap
    run_push_case(VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0u, 4u, false); // extra FRAGMENT
    run_push_case(VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 4u, 8u, false); // crosses boundary

    // Invalid pipeline layout push constant ranges are refused at creation time.
    {
        auto reject_pl_ranges = [&](std::span<const qiv::gfx::vk_wire::WirePushConstantRange> bad_ranges) {
            qiv::gfx::VulkanWireDecoder dec(make_svc());
            std::optional<qiv::gfx::VkWireReader> rr;
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_array<uint64_t>(nullptr, 0u));
            REQUIRE(w.write_array<qiv::gfx::vk_wire::WirePushConstantRange>(bad_ranges));
            const auto rh = w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreatePipelineLayout, 1ULL), rr);
            REQUIRE(rh.vk_result == VK_ERROR_INITIALIZATION_FAILED);
            REQUIRE(dec.session_poisoned());
            dec.destroy_all();
        };
        const std::array<qiv::gfx::vk_wire::WirePushConstantRange, 2> dup_stage = {{
            {static_cast<uint32_t>(VK_SHADER_STAGE_VERTEX_BIT), 0u, 16u},
            {static_cast<uint32_t>(VK_SHADER_STAGE_VERTEX_BIT), 16u, 16u},
        }};
        reject_pl_ranges(dup_stage);
        const std::array<qiv::gfx::vk_wire::WirePushConstantRange, 1> over_max = {{
            {static_cast<uint32_t>(VK_SHADER_STAGE_VERTEX_BIT), 0u, 132u},
        }};
        reject_pl_ranges(over_max);
        const std::array<qiv::gfx::vk_wire::WirePushConstantRange, 1> zero_size = {{
            {static_cast<uint32_t>(VK_SHADER_STAGE_VERTEX_BIT), 0u, 0u},
        }};
        reject_pl_ranges(zero_size);
    }

    REQUIRE(live_handles.load(std::memory_order_acquire) == 0u);
    REQUIRE(reg->global_handles.load(std::memory_order_acquire) == 0u);
}

namespace {

// Builds a valid Vulkan SPIR-V 1.0 shader (exec_model: 0=Vertex, 5=GLCompute) declaring two UBOs
// (set 0 binding 0 and set 1 binding 0). Helper %12 reads set 1; entry point "main" (%4) always
// reads set 0 and calls %12 only when call_set1_helper is true.
std::vector<uint32_t> w2_make_set01_spirv(uint32_t exec_model, bool call_set1_helper) {
    std::vector<uint32_t> w = {
        0x07230203u, 0x00010000u, 0u, 32u, 0u,
        (2u << 16) | 17u, 1u,                                   // OpCapability Shader
        (3u << 16) | 14u, 0u, 1u,                               // OpMemoryModel Logical GLSL450
        (5u << 16) | 15u, exec_model, 4u, 0x6E69616Du, 0u,      // OpEntryPoint <model> %4 "main"
    };
    if (exec_model == 5u) {
        w.insert(w.end(), {(6u << 16) | 16u, 4u, 17u, 1u, 1u, 1u}); // OpExecutionMode %4 LocalSize 1 1 1
    }
    w.insert(w.end(), {
        (3u << 16) | 71u, 7u, 2u,            // OpDecorate %7 Block
        (5u << 16) | 72u, 7u, 0u, 35u, 0u,   // OpMemberDecorate %7 0 Offset 0
        (4u << 16) | 71u, 9u, 34u, 0u,       // OpDecorate %9 DescriptorSet 0
        (4u << 16) | 71u, 9u, 33u, 0u,       // OpDecorate %9 Binding 0
        (4u << 16) | 71u, 10u, 34u, 1u,      // OpDecorate %10 DescriptorSet 1
        (4u << 16) | 71u, 10u, 33u, 0u,      // OpDecorate %10 Binding 0
        (2u << 16) | 19u, 1u,                // %1 = OpTypeVoid
        (3u << 16) | 33u, 2u, 1u,            // %2 = OpTypeFunction %1
        (4u << 16) | 21u, 5u, 32u, 0u,       // %5 = OpTypeInt 32 0
        (4u << 16) | 43u, 5u, 6u, 0u,        // %6 = OpConstant %5 0
        (3u << 16) | 30u, 7u, 5u,            // %7 = OpTypeStruct %5
        (4u << 16) | 32u, 8u, 2u, 7u,        // %8 = OpTypePointer Uniform %7
        (4u << 16) | 32u, 11u, 2u, 5u,       // %11 = OpTypePointer Uniform %5
        (4u << 16) | 59u, 8u, 9u, 2u,        // %9 = OpVariable %8 Uniform (set 0)
        (4u << 16) | 59u, 8u, 10u, 2u,       // %10 = OpVariable %8 Uniform (set 1)
        // Helper %12 referencing set 1 (%10):
        (5u << 16) | 54u, 1u, 12u, 0u, 2u,   // %12 = OpFunction %1 None %2
        (2u << 16) | 248u, 13u,              // %13 = OpLabel
        (5u << 16) | 65u, 11u, 14u, 10u, 6u, // %14 = OpAccessChain %11 %10 %6
        (4u << 16) | 61u, 5u, 15u, 14u,      // %15 = OpLoad %5 %14
        (1u << 16) | 253u,                   // OpReturn
        (1u << 16) | 56u,                    // OpFunctionEnd
        // Entry point %4 ("main") referencing set 0 (%9):
        (5u << 16) | 54u, 1u, 4u, 0u, 2u,    // %4 = OpFunction %1 None %2
        (2u << 16) | 248u, 16u,              // %16 = OpLabel
        (5u << 16) | 65u, 11u, 17u, 9u, 6u,  // %17 = OpAccessChain %11 %9 %6
        (4u << 16) | 61u, 5u, 18u, 17u,      // %18 = OpLoad %5 %17
    });
    if (call_set1_helper) {
        w.insert(w.end(), {(4u << 16) | 57u, 1u, 19u, 12u}); // %19 = OpFunctionCall %1 %12
    }
    w.insert(w.end(), {
        (1u << 16) | 253u,                   // OpReturn
        (1u << 16) | 56u,                    // OpFunctionEnd
    });
    return w;
}

uint64_t w2_create_dsl_single(
    qiv::gfx::VulkanWireDecoder& dec,
    uint64_t& seq,
    uint32_t layout_flags,
    uint32_t desc_type,
    uint32_t stage_flags) {
    std::optional<qiv::gfx::VkWireReader> rr;
    qiv::gfx::VkWireWriter w;
    REQUIRE(w.write_pod<uint32_t>(layout_flags));
    REQUIRE(w.write_pod<uint32_t>(1u)); // bindingCount
    REQUIRE(w.write_pod<uint32_t>(0u)); // binding
    REQUIRE(w.write_pod<uint32_t>(desc_type));
    REQUIRE(w.write_pod<uint32_t>(1u)); // count
    REQUIRE(w.write_pod<uint32_t>(stage_flags));
    REQUIRE(w.write_pod<uint32_t>(0u)); // imm_count
    REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateDescriptorSetLayout, seq++), rr).vk_result ==
            VK_SUCCESS);
    uint64_t id = 0ULL;
    REQUIRE(rr->read_pod(id));
    return id;
}

uint64_t w2_create_pl(
    qiv::gfx::VulkanWireDecoder& dec,
    uint64_t& seq,
    std::span<const uint64_t> set_layouts,
    std::span<const qiv::gfx::vk_wire::WirePushConstantRange> push_ranges = {}) {
    std::optional<qiv::gfx::VkWireReader> rr;
    qiv::gfx::VkWireWriter w;
    REQUIRE(w.write_pod<uint32_t>(0u));
    REQUIRE(w.write_array<uint64_t>(set_layouts));
    REQUIRE(w.write_array<qiv::gfx::vk_wire::WirePushConstantRange>(push_ranges));
    REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreatePipelineLayout, seq++), rr).vk_result == VK_SUCCESS);
    uint64_t id = 0ULL;
    REQUIRE(rr->read_pod(id));
    return id;
}

uint64_t w2_alloc_ds(qiv::gfx::VulkanWireDecoder& dec, uint64_t& seq, uint64_t pool_id, uint64_t dsl_id) {
    std::optional<qiv::gfx::VkWireReader> rr;
    qiv::gfx::VkWireWriter w;
    REQUIRE(w.write_pod<uint64_t>(pool_id));
    const std::array<uint64_t, 1> dsls = {dsl_id};
    REQUIRE(w.write_array<uint64_t>(dsls));
    REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkAllocateDescriptorSets, seq++), rr).vk_result == VK_SUCCESS);
    const auto ids = rr->read_array<uint64_t>(4u);
    REQUIRE(ids.has_value());
    REQUIRE(ids->size() == 1u);
    return (*ids)[0];
}

uint64_t w2_create_compute_pipe(
    qiv::gfx::VulkanWireDecoder& dec, uint64_t& seq, uint64_t cs_id, uint64_t pl_id) {
    std::optional<qiv::gfx::VkWireReader> rr;
    qiv::gfx::VkWireWriter w;
    REQUIRE(w.write_pod<uint64_t>(0ULL));
    REQUIRE(w.write_pod<uint32_t>(1u));
    REQUIRE(w.write_pod<uint32_t>(0u));
    REQUIRE(w.write_pod<uint32_t>(0u));
    REQUIRE(w.write_pod<uint32_t>(VK_SHADER_STAGE_COMPUTE_BIT));
    REQUIRE(w.write_pod<uint64_t>(cs_id));
    REQUIRE(w.write_string("main"));
    REQUIRE(w.write_pod<uint32_t>(0u));
    REQUIRE(w.write_pod<uint64_t>(pl_id));
    REQUIRE(w.write_pod<uint64_t>(0ULL));
    REQUIRE(w.write_pod<int32_t>(-1));
    REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateComputePipelines, seq++), rr).vk_result == VK_SUCCESS);
    const auto ids = rr->read_array<uint64_t>(4u);
    REQUIRE(ids.has_value());
    REQUIRE(ids->size() == 1u);
    return (*ids)[0];
}

} // namespace

TEST_CASE("S2.5 Commit 3 Descriptor set layout compatibility and SPIR-V static reachability",
          "[gfx][vulkan][drawstate]") {
    W2MockState state{};
    g_w2_mock = &state;
    const auto mock_vk = make_w2_mock_dispatch();
    auto reg = std::make_shared<qiv::gfx::VulkanSessionRegistry>();
    std::atomic<uint32_t> live_handles{0u};

    auto make_svc = [&]() {
        qiv::gfx::VulkanHostServices svc{};
        svc.device = reinterpret_cast<VkDevice>(static_cast<uintptr_t>(0x4201u));
        svc.queue = reinterpret_cast<VkQueue>(static_cast<uintptr_t>(0x4202u));
        svc.vk = &mock_vk;
        svc.live_vk_handles = &live_handles;
        svc.session_registry = reg;
        svc.host_caps.api_version = VK_API_VERSION_1_2;
        svc.host_caps.max_vertex_input_bindings = 16u;
        return svc;
    };

    struct DsFixture {
        uint64_t rp_id = 0ULL;
        uint64_t fb_id = 0ULL;
        uint64_t dp_id = 0ULL;
        uint64_t dsl0_a = 0ULL;        // UBO, VERTEX|COMPUTE
        uint64_t dsl1_a = 0ULL;        // UBO, VERTEX|COMPUTE
        uint64_t dsl1_equal = 0ULL;    // separate object ID, identical definition to dsl1_a
        uint64_t dsl_diff_type = 0ULL; // STORAGE_BUFFER instead of UNIFORM_BUFFER
        uint64_t dsl_diff_stage = 0ULL;// FRAGMENT_BIT instead of VERTEX|COMPUTE
        uint64_t pl_main = 0ULL;       // [dsl0_a, dsl1_a], no push constants
        uint64_t pl_diff_s0 = 0ULL;    // [dsl_diff_type, dsl1_a] -> set 1 layout same, incompatible up to set 1
        uint64_t pl_diff_pc = 0ULL;    // [dsl0_a, dsl1_a], push range [0,16) VERTEX -> incompatible push constants
        uint64_t set0 = 0ULL;
        uint64_t set1_a = 0ULL;
        uint64_t set1_equal = 0ULL;
        uint64_t set_diff_type = 0ULL;
        uint64_t set_diff_stage = 0ULL;
        uint64_t gpipe_unused_s1 = 0ULL;
        uint64_t gpipe_uses_s1 = 0ULL;
        uint64_t cpipe_unused_s1 = 0ULL;
        uint64_t cpipe_uses_s1 = 0ULL;
        uint64_t cb_id = 0ULL;
        uint64_t sec_cb_id = 0ULL;
    };

    auto setup = [&](qiv::gfx::VulkanWireDecoder& dec, uint64_t& seq) -> DsFixture {
        DsFixture f{};
        std::optional<qiv::gfx::VkWireReader> rr;
        // Render pass + framebuffer
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_array<qiv::gfx::vk_wire::WireAttachmentDescription>(nullptr, 0u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(VK_PIPELINE_BIND_POINT_GRAPHICS));
            REQUIRE(w.write_array<qiv::gfx::vk_wire::WireAttachmentRef>(nullptr, 0u));
            REQUIRE(w.write_array<qiv::gfx::vk_wire::WireAttachmentRef>(nullptr, 0u));
            REQUIRE(w.write_array<qiv::gfx::vk_wire::WireAttachmentRef>(nullptr, 0u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod(qiv::gfx::vk_wire::WireAttachmentRef{VK_ATTACHMENT_UNUSED, 0u}));
            REQUIRE(w.write_array<uint32_t>(nullptr, 0u));
            REQUIRE(w.write_array<qiv::gfx::vk_wire::WireSubpassDependency>(nullptr, 0u));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateRenderPass, seq++), rr).vk_result == VK_SUCCESS);
            REQUIRE(rr->read_pod(f.rp_id));
        }
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint64_t>(f.rp_id));
            REQUIRE(w.write_pod<uint32_t>(64u));
            REQUIRE(w.write_pod<uint32_t>(64u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_array<uint64_t>(nullptr, 0u));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateFramebuffer, seq++), rr).vk_result ==
                    VK_SUCCESS);
            REQUIRE(rr->read_pod(f.fb_id));
        }
        // Descriptor pool
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(16u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            const std::array<qiv::gfx::vk_wire::WireDescriptorPoolSize, 2> sizes = {{
                {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 16u},
                {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 16u},
            }};
            REQUIRE(w.write_array<qiv::gfx::vk_wire::WireDescriptorPoolSize>(sizes));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateDescriptorPool, seq++), rr).vk_result ==
                    VK_SUCCESS);
            REQUIRE(rr->read_pod(f.dp_id));
        }
        const uint32_t vc_stages = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_COMPUTE_BIT;
        f.dsl0_a = w2_create_dsl_single(dec, seq, 0u, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, vc_stages);
        f.dsl1_a = w2_create_dsl_single(dec, seq, 0u, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, vc_stages);
        f.dsl1_equal = w2_create_dsl_single(dec, seq, 0u, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, vc_stages);
        f.dsl_diff_type = w2_create_dsl_single(dec, seq, 0u, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, vc_stages);
        f.dsl_diff_stage = w2_create_dsl_single(
            dec, seq, 0u, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, VK_SHADER_STAGE_FRAGMENT_BIT);

        const std::array<uint64_t, 2> main_dsls = {f.dsl0_a, f.dsl1_a};
        const std::array<uint64_t, 2> diff_s0_dsls = {f.dsl_diff_type, f.dsl1_a};
        const std::array<qiv::gfx::vk_wire::WirePushConstantRange, 1> pc = {{
            {VK_SHADER_STAGE_VERTEX_BIT, 0u, 16u},
        }};
        f.pl_main = w2_create_pl(dec, seq, main_dsls);
        f.pl_diff_s0 = w2_create_pl(dec, seq, diff_s0_dsls);
        f.pl_diff_pc = w2_create_pl(dec, seq, main_dsls, pc);

        f.set0 = w2_alloc_ds(dec, seq, f.dp_id, f.dsl0_a);
        f.set1_a = w2_alloc_ds(dec, seq, f.dp_id, f.dsl1_a);
        f.set1_equal = w2_alloc_ds(dec, seq, f.dp_id, f.dsl1_equal);
        f.set_diff_type = w2_alloc_ds(dec, seq, f.dp_id, f.dsl_diff_type);
        f.set_diff_stage = w2_alloc_ds(dec, seq, f.dp_id, f.dsl_diff_stage);

        const uint64_t fs_id = w2_create_shader_mod(dec, seq, w2_minimal_fragment_spirv());
        const uint64_t vs_unused = w2_create_shader_mod(dec, seq, w2_make_set01_spirv(0u, false));
        const uint64_t vs_uses = w2_create_shader_mod(dec, seq, w2_make_set01_spirv(0u, true));
        const uint64_t cs_unused = w2_create_shader_mod(dec, seq, w2_make_set01_spirv(5u, false));
        const uint64_t cs_uses = w2_create_shader_mod(dec, seq, w2_make_set01_spirv(5u, true));

        f.gpipe_unused_s1 = w2_create_graphics_pipe(dec, seq, vs_unused, fs_id, f.pl_main, f.rp_id, {}, {});
        f.gpipe_uses_s1 = w2_create_graphics_pipe(dec, seq, vs_uses, fs_id, f.pl_main, f.rp_id, {}, {});
        f.cpipe_unused_s1 = w2_create_compute_pipe(dec, seq, cs_unused, f.pl_main);
        f.cpipe_uses_s1 = w2_create_compute_pipe(dec, seq, cs_uses, f.pl_main);

        uint64_t cp_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateCommandPool, seq++), rr).vk_result == VK_SUCCESS);
            REQUIRE(rr->read_pod(cp_id));
        }
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint64_t>(cp_id));
            REQUIRE(w.write_pod<uint32_t>(VK_COMMAND_BUFFER_LEVEL_PRIMARY));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkAllocateCommandBuffers, seq++), rr).vk_result ==
                    VK_SUCCESS);
            const auto ids = rr->read_array<uint64_t>(4u);
            REQUIRE(ids.has_value());
            f.cb_id = (*ids)[0];
        }
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint64_t>(cp_id));
            REQUIRE(w.write_pod<uint32_t>(VK_COMMAND_BUFFER_LEVEL_SECONDARY));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkAllocateCommandBuffers, seq++), rr).vk_result ==
                    VK_SUCCESS);
            const auto ids = rr->read_array<uint64_t>(4u);
            REQUIRE(ids.has_value());
            f.sec_cb_id = (*ids)[0];
        }
        return f;
    };

    auto begin_rp = [](qiv::vk::QivVkCmdRecorder& rec, const DsFixture& f) {
        VkRenderPassBeginInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        bi.renderPass = reinterpret_cast<VkRenderPass>(static_cast<uintptr_t>(f.rp_id));
        bi.framebuffer = reinterpret_cast<VkFramebuffer>(static_cast<uintptr_t>(f.fb_id));
        bi.renderArea.extent = {64u, 64u};
        rec.cmd_begin_render_pass(&bi, VK_SUBPASS_CONTENTS_INLINE);
    };

    // 1. Shader declaring set 1 (even referenced in an uncalled helper) draws & dispatches with ONLY set 0 bound.
    {
        qiv::gfx::VulkanWireDecoder dec(make_svc());
        uint64_t seq = 1ULL;
        const DsFixture f = setup(dec, seq);
        std::optional<qiv::gfx::VkWireReader> rr;

        qiv::vk::QivVkCmdRecorder rec;
        REQUIRE(rec.begin(0u, nullptr));
        begin_rp(rec, f);
        rec.cmd_bind_pipeline(
            VK_PIPELINE_BIND_POINT_GRAPHICS,
            reinterpret_cast<VkPipeline>(static_cast<uintptr_t>(f.gpipe_unused_s1)));
        const VkDescriptorSet s0 = reinterpret_cast<VkDescriptorSet>(static_cast<uintptr_t>(f.set0));
        rec.cmd_bind_descriptor_sets(
            VK_PIPELINE_BIND_POINT_GRAPHICS,
            reinterpret_cast<VkPipelineLayout>(static_cast<uintptr_t>(f.pl_main)),
            0u, 1u, &s0, 0u, nullptr);
        rec.cmd_draw(3u, 1u, 0u, 0u);
        rec.cmd_end_render_pass();
        rec.cmd_bind_pipeline(
            VK_PIPELINE_BIND_POINT_COMPUTE,
            reinterpret_cast<VkPipeline>(static_cast<uintptr_t>(f.cpipe_unused_s1)));
        rec.cmd_bind_descriptor_sets(
            VK_PIPELINE_BIND_POINT_COMPUTE,
            reinterpret_cast<VkPipelineLayout>(static_cast<uintptr_t>(f.pl_main)),
            0u, 1u, &s0, 0u, nullptr);
        rec.cmd_dispatch(1u, 1u, 1u);
        REQUIRE(rec.end());

        REQUIRE(w2_dispatch(dec, rec.build_blob_packet(f.cb_id, seq++), rr).vk_result == VK_SUCCESS);
        REQUIRE_FALSE(dec.session_poisoned());
        dec.destroy_all();
    }

    // 2. Shader referencing set 1 via OpFunctionCall is ACCEPTED when set 1 comes from a DIFFERENT dsl ID with EQUAL def.
    {
        qiv::gfx::VulkanWireDecoder dec(make_svc());
        uint64_t seq = 1ULL;
        const DsFixture f = setup(dec, seq);
        std::optional<qiv::gfx::VkWireReader> rr;

        qiv::vk::QivVkCmdRecorder rec;
        REQUIRE(rec.begin(0u, nullptr));
        begin_rp(rec, f);
        rec.cmd_bind_pipeline(
            VK_PIPELINE_BIND_POINT_GRAPHICS,
            reinterpret_cast<VkPipeline>(static_cast<uintptr_t>(f.gpipe_uses_s1)));
        const std::array<VkDescriptorSet, 2> sets = {
            reinterpret_cast<VkDescriptorSet>(static_cast<uintptr_t>(f.set0)),
            reinterpret_cast<VkDescriptorSet>(static_cast<uintptr_t>(f.set1_equal)),
        };
        rec.cmd_bind_descriptor_sets(
            VK_PIPELINE_BIND_POINT_GRAPHICS,
            reinterpret_cast<VkPipelineLayout>(static_cast<uintptr_t>(f.pl_main)),
            0u, 2u, sets.data(), 0u, nullptr);
        rec.cmd_draw(3u, 1u, 0u, 0u);
        rec.cmd_end_render_pass();
        rec.cmd_bind_pipeline(
            VK_PIPELINE_BIND_POINT_COMPUTE,
            reinterpret_cast<VkPipeline>(static_cast<uintptr_t>(f.cpipe_uses_s1)));
        rec.cmd_bind_descriptor_sets(
            VK_PIPELINE_BIND_POINT_COMPUTE,
            reinterpret_cast<VkPipelineLayout>(static_cast<uintptr_t>(f.pl_main)),
            0u, 2u, sets.data(), 0u, nullptr);
        rec.cmd_dispatch(1u, 1u, 1u);
        REQUIRE(rec.end());

        REQUIRE(w2_dispatch(dec, rec.build_blob_packet(f.cb_id, seq++), rr).vk_result == VK_SUCCESS);
        REQUIRE_FALSE(dec.session_poisoned());
        dec.destroy_all();
    }

    auto run_refused = [&](auto&& record_fn) {
        qiv::gfx::VulkanWireDecoder dec(make_svc());
        uint64_t seq = 1ULL;
        const DsFixture f = setup(dec, seq);
        std::optional<qiv::gfx::VkWireReader> rr;
        const uint32_t draws_before = state.cmd_draw_calls.load(std::memory_order_acquire);
        const uint32_t dispatches_before = state.cmd_dispatch_calls.load(std::memory_order_acquire);
        qiv::vk::QivVkCmdRecorder rec;
        REQUIRE(rec.begin(0u, nullptr));
        record_fn(dec, seq, f, rec);
        REQUIRE(rec.end());
        const auto rh = w2_dispatch(dec, rec.build_blob_packet(f.cb_id, seq++), rr);
        REQUIRE(rh.vk_result == VK_ERROR_INITIALIZATION_FAILED);
        REQUIRE(dec.session_poisoned());
        REQUIRE(state.cmd_draw_calls.load(std::memory_order_acquire) == draws_before);
        REQUIRE(state.cmd_dispatch_calls.load(std::memory_order_acquire) == dispatches_before);
        dec.destroy_all();
    };

    // 3. Draw referencing set 1 without set 1 bound -> refused.
    run_refused([&](qiv::gfx::VulkanWireDecoder&, uint64_t&, const DsFixture& f, qiv::vk::QivVkCmdRecorder& rec) {
        begin_rp(rec, f);
        rec.cmd_bind_pipeline(
            VK_PIPELINE_BIND_POINT_GRAPHICS,
            reinterpret_cast<VkPipeline>(static_cast<uintptr_t>(f.gpipe_uses_s1)));
        const VkDescriptorSet s0 = reinterpret_cast<VkDescriptorSet>(static_cast<uintptr_t>(f.set0));
        rec.cmd_bind_descriptor_sets(
            VK_PIPELINE_BIND_POINT_GRAPHICS,
            reinterpret_cast<VkPipelineLayout>(static_cast<uintptr_t>(f.pl_main)),
            0u, 1u, &s0, 0u, nullptr);
        rec.cmd_draw(3u, 1u, 0u, 0u);
        rec.cmd_end_render_pass();
    });

    // 4. Compute dispatch referencing set 1 without set 1 bound -> refused.
    run_refused([&](qiv::gfx::VulkanWireDecoder&, uint64_t&, const DsFixture& f, qiv::vk::QivVkCmdRecorder& rec) {
        rec.cmd_bind_pipeline(
            VK_PIPELINE_BIND_POINT_COMPUTE,
            reinterpret_cast<VkPipeline>(static_cast<uintptr_t>(f.cpipe_uses_s1)));
        const VkDescriptorSet s0 = reinterpret_cast<VkDescriptorSet>(static_cast<uintptr_t>(f.set0));
        rec.cmd_bind_descriptor_sets(
            VK_PIPELINE_BIND_POINT_COMPUTE,
            reinterpret_cast<VkPipelineLayout>(static_cast<uintptr_t>(f.pl_main)),
            0u, 1u, &s0, 0u, nullptr);
        rec.cmd_dispatch(1u, 1u, 1u);
    });

    // 5. vkCmdBindDescriptorSets with mismatched descriptor type -> refused.
    run_refused([&](qiv::gfx::VulkanWireDecoder&, uint64_t&, const DsFixture& f, qiv::vk::QivVkCmdRecorder& rec) {
        const VkDescriptorSet bad = reinterpret_cast<VkDescriptorSet>(static_cast<uintptr_t>(f.set_diff_type));
        rec.cmd_bind_descriptor_sets(
            VK_PIPELINE_BIND_POINT_GRAPHICS,
            reinterpret_cast<VkPipelineLayout>(static_cast<uintptr_t>(f.pl_main)),
            1u, 1u, &bad, 0u, nullptr);
    });

    // 6. vkCmdBindDescriptorSets with mismatched stage flags -> refused.
    run_refused([&](qiv::gfx::VulkanWireDecoder&, uint64_t&, const DsFixture& f, qiv::vk::QivVkCmdRecorder& rec) {
        const VkDescriptorSet bad = reinterpret_cast<VkDescriptorSet>(static_cast<uintptr_t>(f.set_diff_stage));
        rec.cmd_bind_descriptor_sets(
            VK_PIPELINE_BIND_POINT_GRAPHICS,
            reinterpret_cast<VkPipelineLayout>(static_cast<uintptr_t>(f.pl_main)),
            1u, 1u, &bad, 0u, nullptr);
    });

    // 7. Set 1 bound with pl_diff_s0 (set 1 def matches, but set 0 differs -> incompatible up to set 1) -> draw refused.
    run_refused([&](qiv::gfx::VulkanWireDecoder&, uint64_t&, const DsFixture& f, qiv::vk::QivVkCmdRecorder& rec) {
        begin_rp(rec, f);
        rec.cmd_bind_pipeline(
            VK_PIPELINE_BIND_POINT_GRAPHICS,
            reinterpret_cast<VkPipeline>(static_cast<uintptr_t>(f.gpipe_uses_s1)));
        const VkDescriptorSet s0 = reinterpret_cast<VkDescriptorSet>(static_cast<uintptr_t>(f.set0));
        const VkDescriptorSet s1 = reinterpret_cast<VkDescriptorSet>(static_cast<uintptr_t>(f.set1_a));
        rec.cmd_bind_descriptor_sets(
            VK_PIPELINE_BIND_POINT_GRAPHICS,
            reinterpret_cast<VkPipelineLayout>(static_cast<uintptr_t>(f.pl_main)),
            0u, 1u, &s0, 0u, nullptr);
        rec.cmd_bind_descriptor_sets(
            VK_PIPELINE_BIND_POINT_GRAPHICS,
            reinterpret_cast<VkPipelineLayout>(static_cast<uintptr_t>(f.pl_diff_s0)),
            1u, 1u, &s1, 0u, nullptr);
        rec.cmd_draw(3u, 1u, 0u, 0u);
        rec.cmd_end_render_pass();
    });

    // 8. Sets bound with pl_diff_pc (different push constant ranges -> incompatible layout) -> dispatch refused.
    run_refused([&](qiv::gfx::VulkanWireDecoder&, uint64_t&, const DsFixture& f, qiv::vk::QivVkCmdRecorder& rec) {
        rec.cmd_bind_pipeline(
            VK_PIPELINE_BIND_POINT_COMPUTE,
            reinterpret_cast<VkPipeline>(static_cast<uintptr_t>(f.cpipe_uses_s1)));
        const std::array<VkDescriptorSet, 2> sets = {
            reinterpret_cast<VkDescriptorSet>(static_cast<uintptr_t>(f.set0)),
            reinterpret_cast<VkDescriptorSet>(static_cast<uintptr_t>(f.set1_a)),
        };
        rec.cmd_bind_descriptor_sets(
            VK_PIPELINE_BIND_POINT_COMPUTE,
            reinterpret_cast<VkPipelineLayout>(static_cast<uintptr_t>(f.pl_diff_pc)),
            0u, 2u, sets.data(), 0u, nullptr);
        rec.cmd_dispatch(1u, 1u, 1u);
    });

    // 9. vkCmdExecuteCommands clears bound descriptor sets -> subsequent dispatch without rebinding sets is refused.
    run_refused([&](qiv::gfx::VulkanWireDecoder& dec, uint64_t& seq, const DsFixture& f, qiv::vk::QivVkCmdRecorder& rec) {
        std::optional<qiv::gfx::VkWireReader> rr;
        qiv::vk::QivVkCmdRecorder srec;
        VkCommandBufferInheritanceInfo inh{};
        inh.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO;
        REQUIRE(srec.begin(0u, &inh));
        REQUIRE(srec.end());
        REQUIRE(w2_dispatch(dec, srec.build_blob_packet(f.sec_cb_id, seq++), rr).vk_result == VK_SUCCESS);

        const std::array<VkDescriptorSet, 2> sets = {
            reinterpret_cast<VkDescriptorSet>(static_cast<uintptr_t>(f.set0)),
            reinterpret_cast<VkDescriptorSet>(static_cast<uintptr_t>(f.set1_a)),
        };
        rec.cmd_bind_descriptor_sets(
            VK_PIPELINE_BIND_POINT_COMPUTE,
            reinterpret_cast<VkPipelineLayout>(static_cast<uintptr_t>(f.pl_main)),
            0u, 2u, sets.data(), 0u, nullptr);
        const VkCommandBuffer sec_h = reinterpret_cast<VkCommandBuffer>(static_cast<uintptr_t>(f.sec_cb_id));
        rec.cmd_execute_commands(1u, &sec_h);
        rec.cmd_bind_pipeline(
            VK_PIPELINE_BIND_POINT_COMPUTE,
            reinterpret_cast<VkPipeline>(static_cast<uintptr_t>(f.cpipe_uses_s1)));
        rec.cmd_dispatch(1u, 1u, 1u);
    });

    REQUIRE(live_handles.load(std::memory_order_acquire) == 0u);
    REQUIRE(reg->global_handles.load(std::memory_order_acquire) == 0u);
}

TEST_CASE("S2.6 Semaphore state and shared-queue stall guard protect the shared VkQueue",
          "[gfx][vulkan][semaphore]") {
    // 0. Pure judge_wait contract checks.
    {
        qiv::gfx::SemaphoreSignalState binary{};
        REQUIRE(qiv::gfx::judge_wait(binary, 0ULL) == qiv::gfx::WaitVerdict::Refuse);
        binary.binary_signal_pending = true;
        REQUIRE(qiv::gfx::judge_wait(binary, 0ULL) == qiv::gfx::WaitVerdict::Ready);

        const qiv::gfx::SemaphoreSignalState timeline{.timeline = true, .timeline_promised = 4ULL};
        REQUIRE(qiv::gfx::judge_wait(timeline, 4ULL) == qiv::gfx::WaitVerdict::Ready);
        REQUIRE(qiv::gfx::judge_wait(timeline, 5ULL) == qiv::gfx::WaitVerdict::Park);
    }

    W2MockState state{};
    state.signal_all_fences = true;
    g_w2_mock = &state;
    const auto mock_vk = make_w2_mock_dispatch();
    auto reg = std::make_shared<qiv::gfx::VulkanSessionRegistry>();
    std::atomic<uint32_t> live_handles{0u};
    std::atomic<uint64_t> next_sync_serial{1ULL};
    std::mutex queue_mutex;

    qiv::gfx::VulkanSyncThread sync_thread(
        [&](uint64_t fence_raw, uint64_t timeout_ns) -> int32_t {
            const auto deadline = std::chrono::steady_clock::now() +
                                  std::chrono::nanoseconds(std::min<uint64_t>(timeout_ns, 5ULL * 1000ULL * 1000ULL));
            while (true) {
                {
                    std::lock_guard lock(state.mu);
                    if (state.signal_all_fences || state.signaled_fences.contains(fence_raw)) {
                        return 0; // VK_SUCCESS
                    }
                }
                if (std::chrono::steady_clock::now() >= deadline) {
                    return 2; // VK_TIMEOUT
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        },
        [&](uint64_t) {
            live_handles.fetch_sub(1u, std::memory_order_relaxed);
        });

    auto make_svc = [&]() {
        qiv::gfx::VulkanHostServices svc{};
        svc.device = reinterpret_cast<VkDevice>(static_cast<uintptr_t>(0x4301u));
        svc.queue = reinterpret_cast<VkQueue>(static_cast<uintptr_t>(0x4302u));
        svc.queue_mutex = &queue_mutex;
        svc.vk = &mock_vk;
        svc.sync_thread = &sync_thread;
        svc.next_sync_serial = &next_sync_serial;
        svc.live_vk_handles = &live_handles;
        svc.session_registry = reg;
        svc.timeline_semaphore_enabled = true;
        svc.host_caps.api_version = VK_API_VERSION_1_2;
        return svc;
    };

    auto create_sem = [](qiv::gfx::VulkanWireDecoder& dec, uint64_t& seq, bool timeline, uint64_t init_val) {
        std::optional<qiv::gfx::VkWireReader> rr;
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(
            timeline ? static_cast<uint32_t>(VK_SEMAPHORE_TYPE_TIMELINE)
                     : static_cast<uint32_t>(VK_SEMAPHORE_TYPE_BINARY)));
        REQUIRE(w.write_pod<uint64_t>(init_val));
        REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateSemaphore, seq++), rr).vk_result == VK_SUCCESS);
        uint64_t id = 0ULL;
        REQUIRE(rr->read_pod(id));
        return id;
    };

    auto create_fence = [](qiv::gfx::VulkanWireDecoder& dec, uint64_t& seq) {
        std::optional<qiv::gfx::VkWireReader> rr;
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateFence, seq++), rr).vk_result == VK_SUCCESS);
        uint64_t id = 0ULL;
        REQUIRE(rr->read_pod(id));
        return id;
    };

    auto alloc_recorded_cb = [](qiv::gfx::VulkanWireDecoder& dec, uint64_t& seq, uint64_t cp_id) {
        std::optional<qiv::gfx::VkWireReader> rr;
        uint64_t cb_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint64_t>(cp_id));
            REQUIRE(w.write_pod<uint32_t>(VK_COMMAND_BUFFER_LEVEL_PRIMARY));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkAllocateCommandBuffers, seq++), rr).vk_result ==
                    VK_SUCCESS);
            const auto ids = rr->read_array<uint64_t>(4u);
            REQUIRE(ids.has_value());
            cb_id = (*ids)[0];
        }
        qiv::vk::QivVkCmdRecorder rec;
        REQUIRE(rec.begin(0u, nullptr));
        REQUIRE(rec.end());
        REQUIRE(w2_dispatch(dec, rec.build_blob_packet(cb_id, seq++), rr).vk_result == VK_SUCCESS);
        return cb_id;
    };

    auto create_cp = [](qiv::gfx::VulkanWireDecoder& dec, uint64_t& seq) {
        std::optional<qiv::gfx::VkWireReader> rr;
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateCommandPool, seq++), rr).vk_result == VK_SUCCESS);
        uint64_t id = 0ULL;
        REQUIRE(rr->read_pod(id));
        return id;
    };

    auto submit_v1 = [](qiv::gfx::VulkanWireDecoder& dec,
                        uint64_t& seq,
                        uint64_t fence_id,
                        std::span<const uint64_t> wait_sems,
                        std::span<const uint64_t> wait_vals,
                        std::span<const uint64_t> cbs,
                        std::span<const uint64_t> sig_sems,
                        std::span<const uint64_t> sig_vals,
                        bool has_timeline) -> VkResult {
        std::optional<qiv::gfx::VkWireReader> rr;
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(1u));
        REQUIRE(w.write_pod<uint64_t>(fence_id));
        REQUIRE(w.write_array<uint64_t>(wait_sems));
        std::vector<uint32_t> stages(wait_sems.size(), VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
        REQUIRE(w.write_array<uint32_t>(stages));
        REQUIRE(w.write_array<uint64_t>(cbs));
        REQUIRE(w.write_array<uint64_t>(sig_sems));
        REQUIRE(w.write_pod<uint8_t>(has_timeline ? 1u : 0u));
        if (has_timeline) {
            REQUIRE(w.write_array<uint64_t>(wait_vals));
            REQUIRE(w.write_array<uint64_t>(sig_vals));
        }
        return static_cast<VkResult>(
            w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkQueueSubmit, seq++), rr).vk_result);
    };

    auto signal_timeline = [](qiv::gfx::VulkanWireDecoder& dec, uint64_t& seq, uint64_t sem_id, uint64_t val) {
        std::optional<qiv::gfx::VkWireReader> rr;
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(sem_id));
        REQUIRE(w.write_pod<uint64_t>(val));
        return static_cast<VkResult>(
            w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkSignalSemaphore, seq++), rr).vk_result);
    };

    // 1. Binary wait with no signal submitted -> refused and never reaches driver.
    {
        qiv::gfx::VulkanWireDecoder dec(make_svc());
        uint64_t seq = 1ULL;
        const uint64_t cp = create_cp(dec, seq);
        const uint64_t cb = alloc_recorded_cb(dec, seq, cp);
        const uint64_t bsem = create_sem(dec, seq, false, 0ULL);
        const uint32_t calls_before = state.queue_submit_calls.load(std::memory_order_acquire);
        const std::array<uint64_t, 1> waits = {bsem};
        const std::array<uint64_t, 1> cbs = {cb};
        REQUIRE(submit_v1(dec, seq, 0ULL, waits, {}, cbs, {}, {}, false) == VK_ERROR_INITIALIZATION_FAILED);
        REQUIRE(dec.session_poisoned());
        REQUIRE(state.queue_submit_calls.load(std::memory_order_acquire) == calls_before);
        dec.destroy_all();
    }

    // 2. Binary signal -> consumed by wait -> second wait refused; duplicate binary signal refused.
    {
        qiv::gfx::VulkanWireDecoder dec(make_svc());
        uint64_t seq = 1ULL;
        const uint64_t cp = create_cp(dec, seq);
        const uint64_t cb1 = alloc_recorded_cb(dec, seq, cp);
        const uint64_t cb2 = alloc_recorded_cb(dec, seq, cp);
        const uint64_t cb3 = alloc_recorded_cb(dec, seq, cp);
        const uint64_t bsem = create_sem(dec, seq, false, 0ULL);
        const std::array<uint64_t, 1> sems = {bsem};
        const std::array<uint64_t, 1> c1 = {cb1};
        const std::array<uint64_t, 1> c2 = {cb2};
        const std::array<uint64_t, 1> c3 = {cb3};
        REQUIRE(submit_v1(dec, seq, 0ULL, {}, {}, c1, sems, {}, false) == VK_SUCCESS);
        REQUIRE(submit_v1(dec, seq, 0ULL, sems, {}, c2, {}, {}, false) == VK_SUCCESS);
        REQUIRE(submit_v1(dec, seq, 0ULL, sems, {}, c3, {}, {}, false) == VK_ERROR_INITIALIZATION_FAILED);
        REQUIRE(dec.session_poisoned());
        dec.destroy_all();
    }
    {
        qiv::gfx::VulkanWireDecoder dec(make_svc());
        uint64_t seq = 1ULL;
        const uint64_t cp = create_cp(dec, seq);
        const uint64_t cb1 = alloc_recorded_cb(dec, seq, cp);
        const uint64_t cb2 = alloc_recorded_cb(dec, seq, cp);
        const uint64_t bsem = create_sem(dec, seq, false, 0ULL);
        const std::array<uint64_t, 1> sems = {bsem};
        const std::array<uint64_t, 1> c1 = {cb1};
        const std::array<uint64_t, 1> c2 = {cb2};
        REQUIRE(submit_v1(dec, seq, 0ULL, {}, {}, c1, sems, {}, false) == VK_SUCCESS);
        const uint32_t calls_before = state.queue_submit_calls.load(std::memory_order_acquire);
        REQUIRE(submit_v1(dec, seq, 0ULL, {}, {}, c2, sems, {}, false) == VK_ERROR_INITIALIZATION_FAILED);
        REQUIRE(dec.session_poisoned());
        REQUIRE(state.queue_submit_calls.load(std::memory_order_acquire) == calls_before);
        dec.destroy_all();
    }

    // 3. Timeline wait unpromised -> parks; later submits queue behind it; second session runs unblocked;
    //    vkSignalSemaphore releases all parked submits in exact FIFO order with serial/fence at submit time.
    {
        qiv::gfx::VulkanWireDecoder dec_a(make_svc());
        qiv::gfx::VulkanWireDecoder dec_b(make_svc());
        uint64_t seq_a = 1ULL;
        uint64_t seq_b = 1ULL;
        const uint64_t cp_a = create_cp(dec_a, seq_a);
        const uint64_t cb_a1 = alloc_recorded_cb(dec_a, seq_a, cp_a);
        const uint64_t cb_a2 = alloc_recorded_cb(dec_a, seq_a, cp_a);
        const uint64_t cb_a3 = alloc_recorded_cb(dec_a, seq_a, cp_a);
        const uint64_t tsem = create_sem(dec_a, seq_a, true, 0ULL);
        const uint64_t bsem_chain = create_sem(dec_a, seq_a, false, 0ULL);
        const uint64_t fence_a1 = create_fence(dec_a, seq_a);
        const uint64_t cp_b = create_cp(dec_b, seq_b);
        const uint64_t cb_b1 = alloc_recorded_cb(dec_b, seq_b, cp_b);

        const uint64_t h_a1 = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(
            dec_a.resource_table().find_command_buffer(cb_a1)->handle));
        const uint64_t h_a2 = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(
            dec_a.resource_table().find_command_buffer(cb_a2)->handle));
        const uint64_t h_a3 = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(
            dec_a.resource_table().find_command_buffer(cb_a3)->handle));
        const uint64_t h_b1 = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(
            dec_b.resource_table().find_command_buffer(cb_b1)->handle));

        {
            std::lock_guard lock(state.mu);
            state.submitted_cb_handles.clear();
        }
        const uint32_t calls_before_park = state.queue_submit_calls.load(std::memory_order_acquire);

        // S1: waits on timeline tsem >= 5, signals binary bsem_chain, with fence_a1 -> must PARK.
        const std::array<uint64_t, 1> w_t5 = {tsem};
        const std::array<uint64_t, 1> wv_5 = {5ULL};
        const std::array<uint64_t, 1> s_b = {bsem_chain};
        const std::array<uint64_t, 1> sv_0 = {0ULL};
        const std::array<uint64_t, 1> c_a1 = {cb_a1};
        REQUIRE(submit_v1(dec_a, seq_a, fence_a1, w_t5, wv_5, c_a1, s_b, sv_0, true) == VK_SUCCESS);
        REQUIRE_FALSE(dec_a.session_poisoned());
        REQUIRE(state.queue_submit_calls.load(std::memory_order_acquire) == calls_before_park);
        REQUIRE(dec_a.resource_table().last_sync_serial() == 0ULL);

        // S2: waits on bsem_chain (which S1 will signal!) -> queues behind S1 without reaching driver.
        const std::array<uint64_t, 1> c_a2 = {cb_a2};
        REQUIRE(submit_v1(dec_a, seq_a, 0ULL, s_b, {}, c_a2, {}, {}, false) == VK_SUCCESS);
        REQUIRE(state.queue_submit_calls.load(std::memory_order_acquire) == calls_before_park);

        // S3 (via vkQueueSubmit2): waits on tsem >= 5 too -> queues behind S2.
        {
            std::optional<qiv::gfx::VkWireReader> rr;
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint64_t>(0ULL));
            REQUIRE(w.write_pod<uint32_t>(0u));
            const std::array<qiv::gfx::vk_wire::WireSemaphoreSubmitInfo, 1> waits = {{
                {tsem, 5ULL, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0u, 0u},
            }};
            const std::array<qiv::gfx::vk_wire::WireCommandBufferSubmitInfo, 1> cbs2 = {{
                {cb_a3, 0u, 0u},
            }};
            REQUIRE(w.write_array<qiv::gfx::vk_wire::WireSemaphoreSubmitInfo>(waits));
            REQUIRE(w.write_array<qiv::gfx::vk_wire::WireCommandBufferSubmitInfo>(cbs2));
            REQUIRE(w.write_array<qiv::gfx::vk_wire::WireSemaphoreSubmitInfo>(nullptr, 0u));
            REQUIRE(w2_dispatch(dec_a, w.finish_packet(QIV_VK_OP_vkQueueSubmit2, seq_a++), rr).vk_result == VK_SUCCESS);
        }
        REQUIRE(state.queue_submit_calls.load(std::memory_order_acquire) == calls_before_park);

        // Second session dec_b submits & completes cleanly while dec_a is parked!
        const std::array<uint64_t, 1> c_b1 = {cb_b1};
        REQUIRE(submit_v1(dec_b, seq_b, 0ULL, {}, {}, c_b1, {}, {}, false) == VK_SUCCESS);
        REQUIRE(dec_b.resource_table().last_sync_serial() > 0ULL);
        REQUIRE(sync_thread.wait_for_serial(dec_b.resource_table().last_sync_serial(), 2000u));
        {
            std::lock_guard lock(state.mu);
            REQUIRE(state.submitted_cb_handles.size() == 1u);
            REQUIRE(state.submitted_cb_handles[0] == h_b1);
        }

        // Raising tsem to 4 is still < 5 -> S1 remains parked.
        REQUIRE(signal_timeline(dec_a, seq_a, tsem, 4ULL) == VK_SUCCESS);
        REQUIRE(dec_a.resource_table().last_sync_serial() == 0ULL);

        // Raising tsem to 5 releases S1, S2, S3 in exact FIFO order!
        REQUIRE(signal_timeline(dec_a, seq_a, tsem, 5ULL) == VK_SUCCESS);
        REQUIRE(dec_a.resource_table().last_sync_serial() > 0ULL);
        REQUIRE(sync_thread.wait_for_serial(dec_a.resource_table().last_sync_serial(), 2000u));
        {
            std::lock_guard lock(state.mu);
            REQUIRE(state.submitted_cb_handles.size() == 4u);
            REQUIRE(state.submitted_cb_handles[0] == h_b1);
            REQUIRE(state.submitted_cb_handles[1] == h_a1);
            REQUIRE(state.submitted_cb_handles[2] == h_a2);
            REQUIRE(state.submitted_cb_handles[3] == h_a3);
        }

        dec_a.destroy_all();
        dec_b.destroy_all();
    }

    // 4. Cap of 32 parked submits per session: 33rd returns VK_ERROR_OUT_OF_HOST_MEMORY (benign);
    //    teardown drops remaining parked submits with 0 leaks.
    {
        qiv::gfx::VulkanWireDecoder dec(make_svc());
        uint64_t seq = 1ULL;
        const uint64_t cp = create_cp(dec, seq);
        const uint64_t cb = alloc_recorded_cb(dec, seq, cp);
        const uint64_t tsem = create_sem(dec, seq, true, 0ULL);
        const std::array<uint64_t, 1> w_t = {tsem};
        const std::array<uint64_t, 1> wv_9 = {9ULL};
        const std::array<uint64_t, 1> cbs = {cb};

        const uint32_t calls_before = state.queue_submit_calls.load(std::memory_order_acquire);
        for (uint32_t i = 0u; i < 32u; ++i) {
            REQUIRE(submit_v1(dec, seq, 0ULL, w_t, wv_9, cbs, {}, {}, true) == VK_SUCCESS);
        }
        REQUIRE(submit_v1(dec, seq, 0ULL, w_t, wv_9, cbs, {}, {}, true) == VK_ERROR_OUT_OF_HOST_MEMORY);
        REQUIRE_FALSE(dec.session_poisoned());
        REQUIRE(state.queue_submit_calls.load(std::memory_order_acquire) == calls_before);
        dec.destroy_all();
    }

    // 5. Host vkQueueSubmit failure restores semaphore state (binary signal remains consumable on retry).
    {
        qiv::gfx::VulkanWireDecoder dec(make_svc());
        uint64_t seq = 1ULL;
        const uint64_t cp = create_cp(dec, seq);
        const uint64_t cb1 = alloc_recorded_cb(dec, seq, cp);
        const uint64_t cb2 = alloc_recorded_cb(dec, seq, cp);
        const uint64_t bsem = create_sem(dec, seq, false, 0ULL);
        const std::array<uint64_t, 1> sems = {bsem};
        const std::array<uint64_t, 1> c1 = {cb1};
        const std::array<uint64_t, 1> c2 = {cb2};

        REQUIRE(submit_v1(dec, seq, 0ULL, {}, {}, c1, sems, {}, false) == VK_SUCCESS);
        state.next_submit_result.store(VK_ERROR_OUT_OF_HOST_MEMORY, std::memory_order_release);
        REQUIRE(submit_v1(dec, seq, 0ULL, sems, {}, c2, {}, {}, false) == VK_ERROR_OUT_OF_HOST_MEMORY);
        REQUIRE_FALSE(dec.session_poisoned());
        // Retry now succeeds because the failed submit rolled back bsem's consumption.
        REQUIRE(submit_v1(dec, seq, 0ULL, sems, {}, c2, {}, {}, false) == VK_SUCCESS);
        // Second wait after successful consume is refused.
        REQUIRE(submit_v1(dec, seq, 0ULL, sems, {}, c2, {}, {}, false) == VK_ERROR_INITIALIZATION_FAILED);
        dec.destroy_all();
    }

    sync_thread.stop();
    REQUIRE(live_handles.load(std::memory_order_acquire) == 0u);
    REQUIRE(reg->global_handles.load(std::memory_order_acquire) == 0u);
}

TEST_CASE("S2.9: VulkanWireRecorder writes length-prefixed packets, zeroes bind tokens, and enforces cap", "[gfx][vulkan][recorder]") {
    using qiv::gfx::VkWireWriter;
    using qiv::gfx::VulkanWireRecorder;

    // 1. Bind packet token bytes are zeroed on sanitize while opcode & metadata stay intact.
    VkWireWriter bw;
    REQUIRE(bw.write_pod<uint32_t>(42u));   // angle_cb_id
    REQUIRE(bw.write_pod<uint32_t>(37u));   // VK_FORMAT_R8G8B8A8_UNORM
    REQUIRE(bw.write_pod<uint32_t>(0x10u)); // usage
    REQUIRE(bw.write_pod<uint32_t>(0u));    // reserved
    std::array<uint8_t, 16> secret_tok{};
    for (size_t i = 0u; i < secret_tok.size(); ++i) {
        secret_tok[i] = static_cast<uint8_t>(0xA0u + i);
    }
    REQUIRE(bw.write_pod(secret_tok));
    const auto bind_pkt = bw.finish_packet(QIV_VK_OP_QIV_BIND_ANDROID_COLOR_BUFFER, 7ULL);
    REQUIRE(bind_pkt.size() == 48u);

    const auto sanitized = VulkanWireRecorder::sanitize_packet_for_recording(bind_pkt);
    REQUIRE(sanitized.size() == bind_pkt.size());
    REQUIRE(std::memcmp(sanitized.data(), bind_pkt.data(), VulkanWireRecorder::kBindTokenOffset) == 0);
    for (size_t i = 0u; i < VulkanWireRecorder::kBindTokenBytes; ++i) {
        REQUIRE(sanitized[VulkanWireRecorder::kBindTokenOffset + i] == 0u);
    }

    // 2. Non-bind packet bytes are preserved verbatim; file format is [u32 len][bytes] capped at max_bytes.
    VkWireWriter hw;
    const QivVkHandshakeRequest hs{};
    REQUIRE(hw.write_pod(hs));
    const auto hs_pkt = hw.finish_packet(QIV_VK_OP_QIV_QUERY_HOST_CAPS, 1ULL);
    REQUIRE(hs_pkt.size() == 32u);

    const auto tmp_file =
        std::filesystem::temp_directory_path() / "qiv_s29_recorder_unit_test.bin";
    std::error_code ec;
    std::filesystem::remove(tmp_file, ec);

    constexpr size_t kTinyCap = (sizeof(uint32_t) + 32u) + (sizeof(uint32_t) + 48u);
    {
        auto rec = VulkanWireRecorder::open_file(tmp_file, kTinyCap);
        REQUIRE(rec.is_open());
        REQUIRE(rec.record(hs_pkt));
        REQUIRE(rec.record(bind_pkt));
        REQUIRE(rec.bytes_written() == kTinyCap);
        REQUIRE_FALSE(rec.capped());
        // Next write exceeds cap -> rejected and recorder marked capped.
        REQUIRE_FALSE(rec.record(hs_pkt));
        REQUIRE(rec.capped());
        rec.flush();
    }

    std::ifstream in(tmp_file, std::ios::binary);
    REQUIRE(in.is_open());
    std::vector<uint8_t> raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    in.close();
    std::filesystem::remove(tmp_file, ec);

    REQUIRE(raw.size() == kTinyCap);
    uint32_t len1 = 0u;
    std::memcpy(&len1, raw.data(), sizeof(len1));
    REQUIRE(len1 == hs_pkt.size());
    REQUIRE(std::memcmp(raw.data() + 4u, hs_pkt.data(), hs_pkt.size()) == 0);

    const size_t off2 = 4u + hs_pkt.size();
    uint32_t len2 = 0u;
    std::memcpy(&len2, raw.data() + off2, sizeof(len2));
    REQUIRE(len2 == bind_pkt.size());
    for (size_t i = 0u; i < VulkanWireRecorder::kBindTokenBytes; ++i) {
        REQUIRE(raw[off2 + 4u + VulkanWireRecorder::kBindTokenOffset + i] == 0u);
    }
    static_assert(VulkanWireRecorder::kMaxRecordedBytes == 64u * 1024u * 1024u);
}

TEST_CASE("S2.9 Dynamic state setters validate feature bits, enums, and host limits",
          "[gfx][vulkan][drawstate]") {
    static std::atomic<uint32_t> s_dyn_calls{0u};
    s_dyn_calls.store(0u, std::memory_order_release);

    W2MockState state{};
    g_w2_mock = &state;
    auto mock_vk = make_w2_mock_dispatch();
    mock_vk.vkCmdSetLineWidth = [](VkCommandBuffer, float) {
        s_dyn_calls.fetch_add(1u, std::memory_order_acq_rel);
    };
    mock_vk.vkCmdSetDepthBias = [](VkCommandBuffer, float, float, float) {
        s_dyn_calls.fetch_add(1u, std::memory_order_acq_rel);
    };
    mock_vk.vkCmdSetDepthBounds = [](VkCommandBuffer, float, float) {
        s_dyn_calls.fetch_add(1u, std::memory_order_acq_rel);
    };
    mock_vk.vkCmdSetStencilCompareMask = [](VkCommandBuffer, VkStencilFaceFlags, uint32_t) {
        s_dyn_calls.fetch_add(1u, std::memory_order_acq_rel);
    };
    mock_vk.vkCmdSetStencilWriteMask = [](VkCommandBuffer, VkStencilFaceFlags, uint32_t) {
        s_dyn_calls.fetch_add(1u, std::memory_order_acq_rel);
    };
    mock_vk.vkCmdSetStencilReference = [](VkCommandBuffer, VkStencilFaceFlags, uint32_t) {
        s_dyn_calls.fetch_add(1u, std::memory_order_acq_rel);
    };
    mock_vk.vkCmdSetCullMode = [](VkCommandBuffer, VkCullModeFlags) {
        s_dyn_calls.fetch_add(1u, std::memory_order_acq_rel);
    };
    mock_vk.vkCmdSetFrontFace = [](VkCommandBuffer, VkFrontFace) {
        s_dyn_calls.fetch_add(1u, std::memory_order_acq_rel);
    };
    mock_vk.vkCmdSetPrimitiveTopology = [](VkCommandBuffer, VkPrimitiveTopology) {
        s_dyn_calls.fetch_add(1u, std::memory_order_acq_rel);
    };
    mock_vk.vkCmdSetDepthTestEnable = [](VkCommandBuffer, VkBool32) {
        s_dyn_calls.fetch_add(1u, std::memory_order_acq_rel);
    };
    mock_vk.vkCmdSetDepthWriteEnable = [](VkCommandBuffer, VkBool32) {
        s_dyn_calls.fetch_add(1u, std::memory_order_acq_rel);
    };
    mock_vk.vkCmdSetDepthCompareOp = [](VkCommandBuffer, VkCompareOp) {
        s_dyn_calls.fetch_add(1u, std::memory_order_acq_rel);
    };
    mock_vk.vkCmdSetDepthBoundsTestEnable = [](VkCommandBuffer, VkBool32) {
        s_dyn_calls.fetch_add(1u, std::memory_order_acq_rel);
    };
    mock_vk.vkCmdSetStencilTestEnable = [](VkCommandBuffer, VkBool32) {
        s_dyn_calls.fetch_add(1u, std::memory_order_acq_rel);
    };
    mock_vk.vkCmdSetStencilOp =
        [](VkCommandBuffer, VkStencilFaceFlags, VkStencilOp, VkStencilOp, VkStencilOp, VkCompareOp) {
            s_dyn_calls.fetch_add(1u, std::memory_order_acq_rel);
        };
    mock_vk.vkCmdSetRasterizerDiscardEnable = [](VkCommandBuffer, VkBool32) {
        s_dyn_calls.fetch_add(1u, std::memory_order_acq_rel);
    };
    mock_vk.vkCmdSetDepthBiasEnable = [](VkCommandBuffer, VkBool32) {
        s_dyn_calls.fetch_add(1u, std::memory_order_acq_rel);
    };
    mock_vk.vkCmdSetPrimitiveRestartEnable = [](VkCommandBuffer, VkBool32) {
        s_dyn_calls.fetch_add(1u, std::memory_order_acq_rel);
    };
    mock_vk.vkCmdSetViewport = [](VkCommandBuffer, uint32_t, uint32_t, const VkViewport*) {
        s_dyn_calls.fetch_add(1u, std::memory_order_acq_rel);
    };
    mock_vk.vkCmdSetScissor = [](VkCommandBuffer, uint32_t, uint32_t, const VkRect2D*) {
        s_dyn_calls.fetch_add(1u, std::memory_order_acq_rel);
    };
    mock_vk.vkCmdSetViewportWithCount = [](VkCommandBuffer, uint32_t, const VkViewport*) {
        s_dyn_calls.fetch_add(1u, std::memory_order_acq_rel);
    };
    mock_vk.vkCmdSetScissorWithCount = [](VkCommandBuffer, uint32_t, const VkRect2D*) {
        s_dyn_calls.fetch_add(1u, std::memory_order_acq_rel);
    };
    mock_vk.vkCmdSetDeviceMask = [](VkCommandBuffer, uint32_t) {
        s_dyn_calls.fetch_add(1u, std::memory_order_acq_rel);
    };

    auto reg = std::make_shared<qiv::gfx::VulkanSessionRegistry>();
    std::atomic<uint32_t> live_handles{0u};

    auto make_svc = [&](uint64_t feature_bits, bool eds1, bool eds2) {
        qiv::gfx::VulkanHostServices svc{};
        svc.device = reinterpret_cast<VkDevice>(static_cast<uintptr_t>(0x4101u));
        svc.queue = reinterpret_cast<VkQueue>(static_cast<uintptr_t>(0x4102u));
        svc.vk = &mock_vk;
        svc.live_vk_handles = &live_handles;
        svc.session_registry = reg;
        svc.host_caps.api_version = VK_API_VERSION_1_2;
        svc.host_caps.feature_bits = feature_bits;
        svc.has_device_limits = true;
        svc.device_limits.maxViewports = 16u;
        svc.device_limits.maxViewportDimensions[0] = 4096u;
        svc.device_limits.maxViewportDimensions[1] = 4096u;
        svc.device_limits.viewportBoundsRange[0] = -8192.0f;
        svc.device_limits.viewportBoundsRange[1] = 8191.0f;
        svc.extended_dynamic_state_enabled = eds1;
        svc.extended_dynamic_state2_enabled = eds2;
        return svc;
    };

    auto run_blob = [&](uint64_t feature_bits, bool eds1, bool eds2, bool expect_ok, auto&& record_fn) {
        qiv::gfx::VulkanWireDecoder dec(make_svc(feature_bits, eds1, eds2));
        uint64_t seq = 1ULL;
        std::optional<qiv::gfx::VkWireReader> rr;

        qiv::gfx::VkWireWriter cpw;
        REQUIRE(cpw.write_pod<uint32_t>(0u));
        REQUIRE(cpw.write_pod<uint32_t>(0u));
        REQUIRE(w2_dispatch(dec, cpw.finish_packet(QIV_VK_OP_vkCreateCommandPool, seq++), rr).vk_result ==
                VK_SUCCESS);
        uint64_t cp_id = 0ULL;
        REQUIRE(rr->read_pod(cp_id));

        qiv::gfx::VkWireWriter cbw;
        REQUIRE(cbw.write_pod(cp_id));
        REQUIRE(cbw.write_pod<uint32_t>(VK_COMMAND_BUFFER_LEVEL_PRIMARY));
        REQUIRE(cbw.write_pod<uint32_t>(1u));
        REQUIRE(w2_dispatch(dec, cbw.finish_packet(QIV_VK_OP_vkAllocateCommandBuffers, seq++), rr).vk_result ==
                VK_SUCCESS);
        std::vector<uint64_t> cb_ids;
        REQUIRE(rr->read_array(cb_ids, 4u));
        REQUIRE(cb_ids.size() == 1u);

        const uint32_t calls_before = s_dyn_calls.load(std::memory_order_acquire);
        qiv::vk::QivVkCmdRecorder rec;
        REQUIRE(rec.begin(0u, nullptr));
        record_fn(rec);
        REQUIRE(rec.end());

        const auto rh = w2_dispatch(dec, rec.build_blob_packet(cb_ids[0], seq++), rr);
        if (expect_ok) {
            REQUIRE(rh.vk_result == VK_SUCCESS);
            REQUIRE_FALSE(dec.session_poisoned());
            REQUIRE(s_dyn_calls.load(std::memory_order_acquire) > calls_before);
        } else {
            REQUIRE(rh.vk_result == VK_ERROR_INITIALIZATION_FAILED);
            REQUIRE(dec.session_poisoned());
            REQUIRE(s_dyn_calls.load(std::memory_order_acquire) == calls_before);
        }
        dec.destroy_all();
    };

    const float kNan = std::numeric_limits<float>::quiet_NaN();
    const float kInf = std::numeric_limits<float>::infinity();

    // 1. vkCmdSetLineWidth (Finding #24: VUID-vkCmdSetLineWidth-lineWidth-00788)
    run_blob(0ULL, false, false, false, [](auto& rec) { rec.cmd_set_line_width(0.0f); });
    run_blob(0ULL, false, false, false, [](auto& rec) { rec.cmd_set_line_width(2.0f); });
    run_blob(0ULL, false, false, false, [&](auto& rec) { rec.cmd_set_line_width(kNan); });
    run_blob(0ULL, false, false, true, [](auto& rec) { rec.cmd_set_line_width(1.0f); });
    run_blob(qiv::gfx::kVkFeatWideLines, false, false, true, [](auto& rec) { rec.cmd_set_line_width(2.5f); });
    run_blob(qiv::gfx::kVkFeatWideLines, false, false, false, [](auto& rec) { rec.cmd_set_line_width(0.0f); });
    run_blob(qiv::gfx::kVkFeatWideLines, false, false, false, [&](auto& rec) { rec.cmd_set_line_width(kInf); });

    // 2. vkCmdSetDepthBias & vkCmdSetDepthBounds
    run_blob(0ULL, false, false, false, [](auto& rec) { rec.cmd_set_depth_bias(0.0f, 0.25f, 0.0f); });
    run_blob(0ULL, false, false, true, [](auto& rec) { rec.cmd_set_depth_bias(1.0f, 0.0f, 0.5f); });
    run_blob(qiv::gfx::kVkFeatDepthBiasClamp, false, false, true, [](auto& rec) {
        rec.cmd_set_depth_bias(1.0f, 0.25f, 0.5f);
    });
    run_blob(0ULL, false, false, false, [](auto& rec) { rec.cmd_set_depth_bounds(-0.1f, 0.5f); });
    run_blob(0ULL, false, false, false, [](auto& rec) { rec.cmd_set_depth_bounds(0.0f, 1.1f); });
    run_blob(0ULL, false, false, false, [&](auto& rec) { rec.cmd_set_depth_bounds(0.0f, kNan); });
    run_blob(0ULL, false, false, true, [](auto& rec) { rec.cmd_set_depth_bounds(0.25f, 0.75f); });

    // 3. Stencil face masks
    run_blob(0ULL, false, false, false, [](auto& rec) {
        rec.cmd_set_stencil_compare_mask(static_cast<VkStencilFaceFlags>(0u), 0xFFu);
    });
    run_blob(0ULL, false, false, false, [](auto& rec) {
        rec.cmd_set_stencil_write_mask(static_cast<VkStencilFaceFlags>(0x8u), 0xFFu);
    });
    run_blob(0ULL, false, false, false, [](auto& rec) {
        rec.cmd_set_stencil_reference(static_cast<VkStencilFaceFlags>(0u), 1u);
    });
    run_blob(0ULL, false, false, true, [](auto& rec) {
        rec.cmd_set_stencil_compare_mask(VK_STENCIL_FACE_FRONT_AND_BACK, 0xFFu);
        rec.cmd_set_stencil_write_mask(VK_STENCIL_FACE_FRONT_BIT, 0xFFu);
        rec.cmd_set_stencil_reference(VK_STENCIL_FACE_BACK_BIT, 1u);
    });

    // 4. Extended Dynamic State 1 & 2 feature gates and enum checks
    run_blob(0ULL, false, false, false, [](auto& rec) { rec.cmd_set_cull_mode(VK_CULL_MODE_BACK_BIT); });
    run_blob(0ULL, true, false, true, [](auto& rec) { rec.cmd_set_cull_mode(VK_CULL_MODE_BACK_BIT); });
    run_blob(0ULL, true, false, false, [](auto& rec) {
        rec.cmd_set_cull_mode(static_cast<VkCullModeFlags>(0x10u));
    });
    run_blob(0ULL, true, false, false, [](auto& rec) {
        rec.cmd_set_primitive_topology(VK_PRIMITIVE_TOPOLOGY_PATCH_LIST);
    });
    run_blob(0ULL, true, false, false, [](auto& rec) {
        rec.cmd_set_primitive_topology(VK_PRIMITIVE_TOPOLOGY_LINE_LIST_WITH_ADJACENCY);
    });
    run_blob(0ULL, true, false, true, [](auto& rec) {
        rec.cmd_set_primitive_topology(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
    });
    run_blob(0ULL, true, false, false, [](auto& rec) { rec.cmd_set_depth_bounds_test_enable(VK_TRUE); });
    run_blob(qiv::gfx::kVkFeatDepthBounds, true, false, true, [](auto& rec) {
        rec.cmd_set_depth_bounds_test_enable(VK_TRUE);
    });
    run_blob(0ULL, false, false, false, [](auto& rec) { rec.cmd_set_rasterizer_discard_enable(VK_FALSE); });
    run_blob(0ULL, false, true, true, [](auto& rec) {
        rec.cmd_set_rasterizer_discard_enable(VK_FALSE);
        rec.cmd_set_depth_bias_enable(VK_FALSE);
        rec.cmd_set_primitive_restart_enable(VK_FALSE);
    });

    // 5. Viewports, scissors, and device mask
    const VkViewport good_vp{0.0f, 0.0f, 640.0f, 480.0f, 0.0f, 1.0f};
    const VkViewport flip_vp{0.0f, 480.0f, 640.0f, -480.0f, 0.0f, 1.0f};
    const VkViewport zero_w_vp{0.0f, 0.0f, 0.0f, 480.0f, 0.0f, 1.0f};
    const VkViewport oob_dim_vp{0.0f, 0.0f, 5000.0f, 480.0f, 0.0f, 1.0f};
    const VkViewport oob_range_vp{8000.0f, 0.0f, 500.0f, 480.0f, 0.0f, 1.0f};
    const std::array<VkViewport, 2> two_vps{good_vp, good_vp};

    run_blob(0ULL, false, false, true, [&](auto& rec) { rec.cmd_set_viewport(0u, 1u, &good_vp); });
    run_blob(0ULL, false, false, true, [&](auto& rec) { rec.cmd_set_viewport(0u, 1u, &flip_vp); });
    run_blob(0ULL, false, false, false, [&](auto& rec) { rec.cmd_set_viewport(1u, 1u, &good_vp); });
    run_blob(0ULL, false, false, false, [&](auto& rec) { rec.cmd_set_viewport(0u, 2u, two_vps.data()); });
    run_blob(qiv::gfx::kVkFeatMultiViewport, false, false, true, [&](auto& rec) {
        rec.cmd_set_viewport(0u, 2u, two_vps.data());
    });
    run_blob(0ULL, false, false, false, [&](auto& rec) { rec.cmd_set_viewport(0u, 1u, &zero_w_vp); });
    run_blob(0ULL, false, false, false, [&](auto& rec) { rec.cmd_set_viewport(0u, 1u, &oob_dim_vp); });
    run_blob(0ULL, false, false, false, [&](auto& rec) { rec.cmd_set_viewport(0u, 1u, &oob_range_vp); });
    run_blob(0ULL, false, false, false, [&](auto& rec) { rec.cmd_set_viewport_with_count(1u, &good_vp); });
    run_blob(0ULL, true, false, true, [&](auto& rec) { rec.cmd_set_viewport_with_count(1u, &good_vp); });

    const VkRect2D good_sc{{0, 0}, {640u, 480u}};
    const VkRect2D neg_sc{{-1, 0}, {640u, 480u}};
    const VkRect2D ovf_sc{{std::numeric_limits<int32_t>::max(), 0}, {1u, 1u}};
    run_blob(0ULL, false, false, true, [&](auto& rec) { rec.cmd_set_scissor(0u, 1u, &good_sc); });
    run_blob(0ULL, false, false, false, [&](auto& rec) { rec.cmd_set_scissor(0u, 1u, &neg_sc); });
    run_blob(0ULL, false, false, false, [&](auto& rec) { rec.cmd_set_scissor(0u, 1u, &ovf_sc); });
    run_blob(0ULL, false, false, false, [&](auto& rec) { rec.cmd_set_scissor_with_count(1u, &good_sc); });
    run_blob(0ULL, true, false, true, [&](auto& rec) { rec.cmd_set_scissor_with_count(1u, &good_sc); });

    run_blob(0ULL, false, false, false, [](auto& rec) { rec.cmd_set_device_mask(0x2u); });
    run_blob(0ULL, false, false, true, [](auto& rec) { rec.cmd_set_device_mask(0x1u); });

    // 6. vkCreateImage BLOCK_TEXEL_VIEW_COMPATIBLE_BIT (Finding #25: VUID-VkImageCreateInfo-flags-01572/01573)
    {
        auto send_create_img = [&](uint32_t img_flags, VkFormat fmt) {
            qiv::gfx::VulkanWireDecoder dec(make_svc(0ULL, false, false));
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(img_flags));
            REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_TYPE_2D));
            REQUIRE(w.write_pod<uint32_t>(static_cast<uint32_t>(fmt)));
            REQUIRE(w.write_pod<uint32_t>(16u)); // width
            REQUIRE(w.write_pod<uint32_t>(16u)); // height
            REQUIRE(w.write_pod<uint32_t>(1u));  // depth
            REQUIRE(w.write_pod<uint32_t>(1u));  // mipLevels
            REQUIRE(w.write_pod<uint32_t>(1u));  // arrayLayers
            REQUIRE(w.write_pod<uint32_t>(VK_SAMPLE_COUNT_1_BIT));
            REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_TILING_OPTIMAL));
            REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_USAGE_SAMPLED_BIT));
            REQUIRE(w.write_pod<uint32_t>(VK_SHARING_MODE_EXCLUSIVE));
            REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_LAYOUT_UNDEFINED));
            REQUIRE(w.write_pod<uint32_t>(0u));  // qf_count
            std::optional<qiv::gfx::VkWireReader> rr;
            const auto rh = w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateImage, 1ULL), rr);
            dec.destroy_all();
            return rh.vk_result;
        };
        // Uncompressed format with BLOCK_TEXEL_VIEW_COMPATIBLE_BIT -> refused (01572)
        REQUIRE(send_create_img(
                    VK_IMAGE_CREATE_BLOCK_TEXEL_VIEW_COMPATIBLE_BIT | VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT,
                    VK_FORMAT_R8G8B8A8_UNORM) == VK_ERROR_INITIALIZATION_FAILED);
        // Compressed format without MUTABLE_FORMAT_BIT -> refused (01573)
        REQUIRE(send_create_img(
                    VK_IMAGE_CREATE_BLOCK_TEXEL_VIEW_COMPATIBLE_BIT,
                    VK_FORMAT_BC1_RGBA_UNORM_BLOCK) == VK_ERROR_INITIALIZATION_FAILED);
        // Compressed format with MUTABLE_FORMAT_BIT -> accepted
        REQUIRE(send_create_img(
                    VK_IMAGE_CREATE_BLOCK_TEXEL_VIEW_COMPATIBLE_BIT | VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT,
                    VK_FORMAT_BC1_RGBA_UNORM_BLOCK) == VK_SUCCESS);
    }

    // 7. vkCreateRenderPass(2) validates layout & aspectMask even on VK_ATTACHMENT_UNUSED (Finding #26)
    {
        auto send_rp1_unused_ds = [&](uint32_t ds_layout) {
            qiv::gfx::VulkanWireDecoder dec(make_svc(0ULL, false, false));
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u)); // flags
            REQUIRE(w.write_array<qiv::gfx::vk_wire::WireAttachmentDescription>(nullptr, 0u));
            REQUIRE(w.write_pod<uint32_t>(1u)); // 1 subpass
            REQUIRE(w.write_pod<uint32_t>(0u)); // sp_flags
            REQUIRE(w.write_pod<uint32_t>(VK_PIPELINE_BIND_POINT_GRAPHICS));
            REQUIRE(w.write_array<qiv::gfx::vk_wire::WireAttachmentRef>(nullptr, 0u));
            REQUIRE(w.write_array<qiv::gfx::vk_wire::WireAttachmentRef>(nullptr, 0u));
            REQUIRE(w.write_array<qiv::gfx::vk_wire::WireAttachmentRef>(nullptr, 0u));
            REQUIRE(w.write_pod<uint32_t>(1u)); // has_ds = 1
            REQUIRE(w.write_pod(qiv::gfx::vk_wire::WireAttachmentRef{VK_ATTACHMENT_UNUSED, ds_layout}));
            REQUIRE(w.write_array<uint32_t>(nullptr, 0u)); // preserve
            REQUIRE(w.write_array<qiv::gfx::vk_wire::WireSubpassDependency>(nullptr, 0u));
            std::optional<qiv::gfx::VkWireReader> rr;
            const auto rh = w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateRenderPass, 1ULL), rr);
            dec.destroy_all();
            return rh.vk_result;
        };
        REQUIRE(send_rp1_unused_ds(60716904u) == VK_ERROR_INITIALIZATION_FAILED);
        REQUIRE(send_rp1_unused_ds(static_cast<uint32_t>(VK_IMAGE_LAYOUT_UNDEFINED)) == VK_SUCCESS);
    }

    REQUIRE(live_handles.load(std::memory_order_acquire) == 0u);
    REQUIRE(reg->global_handles.load(std::memory_order_acquire) == 0u);
}

TEST_CASE("S2.9 Unbound buffer/image memory and clear/query-copy validation (Finding #27)",
          "[gfx][vulkan][drawstate]") {
    static std::atomic<uint32_t> s_cmd_calls{0u};
    s_cmd_calls.store(0u, std::memory_order_release);

    W2MockState state{};
    g_w2_mock = &state;
    auto mock_vk = make_w2_mock_dispatch();
    mock_vk.vkCmdFillBuffer = [](VkCommandBuffer, VkBuffer, VkDeviceSize, VkDeviceSize, uint32_t) {
        s_cmd_calls.fetch_add(1u, std::memory_order_acq_rel);
    };
    mock_vk.vkCmdUpdateBuffer = [](VkCommandBuffer, VkBuffer, VkDeviceSize, VkDeviceSize, const void*) {
        s_cmd_calls.fetch_add(1u, std::memory_order_acq_rel);
    };
    mock_vk.vkCmdClearColorImage =
        [](VkCommandBuffer, VkImage, VkImageLayout, const VkClearColorValue*, uint32_t, const VkImageSubresourceRange*) {
            s_cmd_calls.fetch_add(1u, std::memory_order_acq_rel);
        };
    mock_vk.vkCmdCopyQueryPoolResults =
        [](VkCommandBuffer, VkQueryPool, uint32_t, uint32_t, VkBuffer, VkDeviceSize, VkDeviceSize, VkQueryResultFlags) {
            s_cmd_calls.fetch_add(1u, std::memory_order_acq_rel);
        };
    mock_vk.vkCreateQueryPool = [](VkDevice, const VkQueryPoolCreateInfo*, const VkAllocationCallbacks*, VkQueryPool* out) {
        *out = reinterpret_cast<VkQueryPool>(static_cast<uintptr_t>(0x7701u));
        return VK_SUCCESS;
    };
    mock_vk.vkDestroyQueryPool = [](VkDevice, VkQueryPool, const VkAllocationCallbacks*) {};

    auto reg = std::make_shared<qiv::gfx::VulkanSessionRegistry>();
    std::atomic<uint32_t> live_handles{0u};

    auto make_real_like_svc = [&]() {
        qiv::gfx::VulkanHostServices svc{};
        svc.physical_device = reinterpret_cast<VkPhysicalDevice>(static_cast<uintptr_t>(0x4100u));
        svc.device = reinterpret_cast<VkDevice>(static_cast<uintptr_t>(0x4101u));
        svc.queue = reinterpret_cast<VkQueue>(static_cast<uintptr_t>(0x4102u));
        svc.vk = &mock_vk;
        svc.live_vk_handles = &live_handles;
        svc.session_registry = reg;
        svc.host_caps.api_version = VK_API_VERSION_1_2;
        svc.host_caps.feature_bits = qiv::gfx::kVkFeatTextureCompressionBC;
        svc.memory_properties.memoryTypeCount = 1u;
        svc.memory_properties.memoryTypes[0] = {
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
            0u};
        svc.memory_properties.memoryHeapCount = 1u;
        svc.memory_properties.memoryHeaps[0] = {1024ULL * 1024ULL * 64ULL, VK_MEMORY_HEAP_DEVICE_LOCAL_BIT};
        svc.device_local_type_index = 0u;
        svc.host_coherent_type_index = 0u;
        svc.device_local_type_mask = 1u;
        svc.host_coherent_type_mask = 1u;
        return svc;
    };

    auto setup_cb = [&](qiv::gfx::VulkanWireDecoder& dec, uint64_t& seq) -> uint64_t {
        std::optional<qiv::gfx::VkWireReader> rr;
        qiv::gfx::VkWireWriter cpw;
        REQUIRE(cpw.write_pod<uint32_t>(0u));
        REQUIRE(cpw.write_pod<uint32_t>(0u));
        REQUIRE(w2_dispatch(dec, cpw.finish_packet(QIV_VK_OP_vkCreateCommandPool, seq++), rr).vk_result == VK_SUCCESS);
        uint64_t cp_id = 0ULL;
        REQUIRE(rr->read_pod(cp_id));
        qiv::gfx::VkWireWriter cbw;
        REQUIRE(cbw.write_pod(cp_id));
        REQUIRE(cbw.write_pod<uint32_t>(VK_COMMAND_BUFFER_LEVEL_PRIMARY));
        REQUIRE(cbw.write_pod<uint32_t>(1u));
        REQUIRE(w2_dispatch(dec, cbw.finish_packet(QIV_VK_OP_vkAllocateCommandBuffers, seq++), rr).vk_result == VK_SUCCESS);
        std::vector<uint64_t> cb_ids;
        REQUIRE(rr->read_array(cb_ids, 4u));
        REQUIRE(cb_ids.size() == 1u);
        return cb_ids[0];
    };

    auto create_buf = [&](qiv::gfx::VulkanWireDecoder& dec, uint64_t& seq, uint32_t usage, bool bind_mem) -> uint64_t {
        std::optional<qiv::gfx::VkWireReader> rr;
        qiv::gfx::VkWireWriter bw;
        REQUIRE(bw.write_pod<uint32_t>(0u));
        REQUIRE(bw.write_pod<uint32_t>(usage));
        REQUIRE(bw.write_pod<uint64_t>(256ULL));
        REQUIRE(bw.write_pod<uint32_t>(VK_SHARING_MODE_EXCLUSIVE));
        REQUIRE(bw.write_pod<uint32_t>(0u));
        REQUIRE(w2_dispatch(dec, bw.finish_packet(QIV_VK_OP_vkCreateBuffer, seq++), rr).vk_result == VK_SUCCESS);
        uint64_t buf_id = 0ULL;
        REQUIRE(rr->read_pod(buf_id));
        if (bind_mem) {
            qiv::gfx::VkWireWriter mw;
            REQUIRE(mw.write_pod<uint64_t>(4096ULL));
            REQUIRE(mw.write_pod<uint32_t>(0u));
            REQUIRE(mw.write_pod<uint32_t>(0u));
            REQUIRE(mw.write_pod<uint64_t>(0ULL));
            REQUIRE(w2_dispatch(dec, mw.finish_packet(QIV_VK_OP_vkAllocateMemory, seq++), rr).vk_result == VK_SUCCESS);
            uint64_t mem_id = 0ULL;
            REQUIRE(rr->read_pod(mem_id));
            qiv::gfx::VkWireWriter bindw;
            REQUIRE(bindw.write_pod(buf_id));
            REQUIRE(bindw.write_pod(mem_id));
            REQUIRE(bindw.write_pod<uint64_t>(0ULL));
            REQUIRE(w2_dispatch(dec, bindw.finish_packet(QIV_VK_OP_vkBindBufferMemory, seq++), rr).vk_result == VK_SUCCESS);
        }
        return buf_id;
    };

    auto create_img = [&](qiv::gfx::VulkanWireDecoder& dec, uint64_t& seq, uint32_t fmt, bool bind_mem) -> uint64_t {
        std::optional<qiv::gfx::VkWireReader> rr;
        qiv::gfx::VkWireWriter iw;
        REQUIRE(iw.write_pod<uint32_t>(0u));
        REQUIRE(iw.write_pod<uint32_t>(VK_IMAGE_TYPE_2D));
        REQUIRE(iw.write_pod<uint32_t>(fmt));
        REQUIRE(iw.write_pod<uint32_t>(16u));
        REQUIRE(iw.write_pod<uint32_t>(16u));
        REQUIRE(iw.write_pod<uint32_t>(1u));
        REQUIRE(iw.write_pod<uint32_t>(1u));
        REQUIRE(iw.write_pod<uint32_t>(1u));
        REQUIRE(iw.write_pod<uint32_t>(VK_SAMPLE_COUNT_1_BIT));
        REQUIRE(iw.write_pod<uint32_t>(VK_IMAGE_TILING_OPTIMAL));
        REQUIRE(iw.write_pod<uint32_t>(VK_IMAGE_USAGE_TRANSFER_DST_BIT));
        REQUIRE(iw.write_pod<uint32_t>(VK_SHARING_MODE_EXCLUSIVE));
        REQUIRE(iw.write_pod<uint32_t>(VK_IMAGE_LAYOUT_UNDEFINED));
        REQUIRE(iw.write_pod<uint32_t>(0u));
        REQUIRE(w2_dispatch(dec, iw.finish_packet(QIV_VK_OP_vkCreateImage, seq++), rr).vk_result == VK_SUCCESS);
        uint64_t img_id = 0ULL;
        REQUIRE(rr->read_pod(img_id));
        if (bind_mem) {
            qiv::gfx::VkWireWriter mw;
            REQUIRE(mw.write_pod<uint64_t>(8192ULL));
            REQUIRE(mw.write_pod<uint32_t>(0u));
            REQUIRE(mw.write_pod<uint32_t>(0u));
            REQUIRE(mw.write_pod<uint64_t>(0ULL));
            REQUIRE(w2_dispatch(dec, mw.finish_packet(QIV_VK_OP_vkAllocateMemory, seq++), rr).vk_result == VK_SUCCESS);
            uint64_t mem_id = 0ULL;
            REQUIRE(rr->read_pod(mem_id));
            qiv::gfx::VkWireWriter bindw;
            REQUIRE(bindw.write_pod(img_id));
            REQUIRE(bindw.write_pod(mem_id));
            REQUIRE(bindw.write_pod<uint64_t>(0ULL));
            REQUIRE(w2_dispatch(dec, bindw.finish_packet(QIV_VK_OP_vkBindImageMemory, seq++), rr).vk_result == VK_SUCCESS);
        }
        return img_id;
    };

    // 1. Unbound VkBuffer rejected on vkCmdFillBuffer (VUID-vkCmdFillBuffer-dstBuffer-00031), bound succeeds.
    for (bool bind_mem : {false, true}) {
        qiv::gfx::VulkanWireDecoder dec(make_real_like_svc());
        uint64_t seq = 1ULL;
        const uint64_t cb_id = setup_cb(dec, seq);
        const uint64_t buf_id = create_buf(dec, seq, VK_BUFFER_USAGE_TRANSFER_DST_BIT, bind_mem);
        const uint32_t before = s_cmd_calls.load(std::memory_order_acquire);
        qiv::vk::QivVkCmdRecorder rec;
        REQUIRE(rec.begin(0u, nullptr));
        rec.cmd_fill_buffer(reinterpret_cast<VkBuffer>(static_cast<uintptr_t>(buf_id)), 0ULL, 64ULL, 0u);
        REQUIRE(rec.end());
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto rh = w2_dispatch(dec, rec.build_blob_packet(cb_id, seq++), rr);
        if (bind_mem) {
            REQUIRE(rh.vk_result == VK_SUCCESS);
            REQUIRE(s_cmd_calls.load(std::memory_order_acquire) == before + 1u);
        } else {
            REQUIRE(rh.vk_result == VK_ERROR_INITIALIZATION_FAILED);
            REQUIRE(dec.session_poisoned());
            REQUIRE(s_cmd_calls.load(std::memory_order_acquire) == before);
        }
        dec.destroy_all();
    }

    // 2. Unbound VkImage rejected on vkCmdClearColorImage; compressed format rejected even when bound.
    for (int mode = 0; mode < 3; ++mode) {
        qiv::gfx::VulkanWireDecoder dec(make_real_like_svc());
        uint64_t seq = 1ULL;
        const uint64_t cb_id = setup_cb(dec, seq);
        const uint32_t fmt = (mode == 2) ? static_cast<uint32_t>(VK_FORMAT_BC1_RGBA_UNORM_BLOCK)
                                         : static_cast<uint32_t>(VK_FORMAT_R8G8B8A8_UNORM);
        const bool bind_mem = (mode != 0);
        const uint64_t img_id = create_img(dec, seq, fmt, bind_mem);
        const uint32_t before = s_cmd_calls.load(std::memory_order_acquire);
        qiv::vk::QivVkCmdRecorder rec;
        REQUIRE(rec.begin(0u, nullptr));
        const VkImageSubresourceRange rng{VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
        const VkClearColorValue cv{{0.0f, 0.0f, 0.0f, 1.0f}};
        rec.cmd_clear_color_image(
            reinterpret_cast<VkImage>(static_cast<uintptr_t>(img_id)),
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cv, 1u, &rng);
        REQUIRE(rec.end());
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto rh = w2_dispatch(dec, rec.build_blob_packet(cb_id, seq++), rr);
        if (mode == 1) {
            REQUIRE(rh.vk_result == VK_SUCCESS);
            REQUIRE(s_cmd_calls.load(std::memory_order_acquire) == before + 1u);
        } else {
            REQUIRE(rh.vk_result == VK_ERROR_INITIALIZATION_FAILED);
            REQUIRE(dec.session_poisoned());
            REQUIRE(s_cmd_calls.load(std::memory_order_acquire) == before);
        }
        dec.destroy_all();
    }

    // 3. vkCmdCopyQueryPoolResults validates bound memory, TRANSFER_DST_BIT, stride alignment, and timestamp PARTIAL_BIT.
    for (int mode = 0; mode < 5; ++mode) {
        qiv::gfx::VulkanWireDecoder dec(make_real_like_svc());
        uint64_t seq = 1ULL;
        const uint64_t cb_id = setup_cb(dec, seq);
        const bool bind_mem = (mode != 0);
        const uint32_t usage = (mode == 1) ? static_cast<uint32_t>(VK_BUFFER_USAGE_VERTEX_BUFFER_BIT)
                                           : static_cast<uint32_t>(VK_BUFFER_USAGE_TRANSFER_DST_BIT);
        const uint64_t buf_id = create_buf(dec, seq, usage, bind_mem);
        std::optional<qiv::gfx::VkWireReader> rr;
        qiv::gfx::VkWireWriter qpw;
        REQUIRE(qpw.write_pod<uint32_t>(0u));
        REQUIRE(qpw.write_pod<uint32_t>(VK_QUERY_TYPE_TIMESTAMP));
        REQUIRE(qpw.write_pod<uint32_t>(4u));
        REQUIRE(qpw.write_pod<uint32_t>(0u));
        REQUIRE(w2_dispatch(dec, qpw.finish_packet(QIV_VK_OP_vkCreateQueryPool, seq++), rr).vk_result == VK_SUCCESS);
        uint64_t qp_id = 0ULL;
        REQUIRE(rr->read_pod(qp_id));

        const uint64_t stride = (mode == 2) ? 4ULL : 8ULL; // 64-bit queries require 8-byte stride alignment
        const VkQueryResultFlags flags = (mode == 3)
                                             ? (VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_PARTIAL_BIT)
                                             : VK_QUERY_RESULT_64_BIT;
        const uint32_t before = s_cmd_calls.load(std::memory_order_acquire);
        qiv::vk::QivVkCmdRecorder rec;
        REQUIRE(rec.begin(0u, nullptr));
        rec.cmd_copy_query_pool_results(
            reinterpret_cast<VkQueryPool>(static_cast<uintptr_t>(qp_id)),
            0u, 2u, reinterpret_cast<VkBuffer>(static_cast<uintptr_t>(buf_id)), 0ULL, stride, flags);
        REQUIRE(rec.end());
        const auto rh = w2_dispatch(dec, rec.build_blob_packet(cb_id, seq++), rr);
        if (mode == 4) {
            REQUIRE(rh.vk_result == VK_SUCCESS);
            REQUIRE(s_cmd_calls.load(std::memory_order_acquire) == before + 1u);
        } else {
            REQUIRE(rh.vk_result == VK_ERROR_INITIALIZATION_FAILED);
            REQUIRE(dec.session_poisoned());
            REQUIRE(s_cmd_calls.load(std::memory_order_acquire) == before);
        }
        dec.destroy_all();
    }

    REQUIRE(live_handles.load(std::memory_order_acquire) == 0u);
    REQUIRE(reg->global_handles.load(std::memory_order_acquire) == 0u);
}

TEST_CASE("S5.0 RenderPass2 stencil LOAD with UNDEFINED initialLayout rejected (Finding #28)",
          "[gfx][vulkan][drawstate]") {
    W2MockState state{};
    g_w2_mock = &state;
    auto mock_vk = make_w2_mock_dispatch();
    mock_vk.vkCreateRenderPass2 =
        [](VkDevice, const VkRenderPassCreateInfo2*, const VkAllocationCallbacks*, VkRenderPass* out) {
            *out = reinterpret_cast<VkRenderPass>(static_cast<uintptr_t>(0x8801u));
            return VK_SUCCESS;
        };
    mock_vk.vkDestroyRenderPass = [](VkDevice, VkRenderPass, const VkAllocationCallbacks*) {};

    auto reg = std::make_shared<qiv::gfx::VulkanSessionRegistry>();
    std::atomic<uint32_t> live_handles{0u};

    auto run_rp2 = [&](VkFormat fmt, uint32_t init_lay, uint32_t final_lay, uint32_t load_op,
                       uint32_t stencil_load_op, uint32_t has_sl, uint32_t s_init, uint32_t s_final) {
        qiv::gfx::VulkanHostServices svc{};
        svc.physical_device = reinterpret_cast<VkPhysicalDevice>(static_cast<uintptr_t>(0x5100u));
        svc.device = reinterpret_cast<VkDevice>(static_cast<uintptr_t>(0x5101u));
        svc.queue = reinterpret_cast<VkQueue>(static_cast<uintptr_t>(0x5102u));
        svc.vk = &mock_vk;
        svc.live_vk_handles = &live_handles;
        svc.session_registry = reg;
        svc.host_caps.api_version = VK_API_VERSION_1_2;
        svc.host_caps.vk12_feature_bits = qiv::gfx::kVk12FeatSeparateDepthStencilLayouts;

        qiv::gfx::VulkanWireDecoder dec(svc);
        std::optional<qiv::gfx::VkWireReader> rr;
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u));
        qiv::gfx::vk_wire::WireAttachmentDescription2 a{};
        a.format = static_cast<uint32_t>(fmt);
        a.samples = VK_SAMPLE_COUNT_1_BIT;
        a.load_op = load_op;
        a.store_op = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        a.stencil_load_op = stencil_load_op;
        a.stencil_store_op = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        a.initial_layout = init_lay;
        a.final_layout = final_lay;
        a.has_stencil_layout = has_sl;
        a.stencil_initial_layout = s_init;
        a.stencil_final_layout = s_final;
        REQUIRE(w.write_array(&a, 1u));
        REQUIRE(w.write_pod<uint32_t>(1u)); // 1 subpass
        REQUIRE(w.write_pod<uint32_t>(0u)); // sp_flags
        REQUIRE(w.write_pod<uint32_t>(VK_PIPELINE_BIND_POINT_GRAPHICS));
        REQUIRE(w.write_pod<uint32_t>(0u)); // view_mask
        REQUIRE(w.write_pod<uint64_t>(0ULL)); // inputs
        REQUIRE(w.write_pod<uint64_t>(0ULL)); // colors
        REQUIRE(w.write_pod<uint64_t>(0ULL)); // resolves
        REQUIRE(w.write_pod<uint32_t>(0u)); // has_ds
        qiv::gfx::vk_wire::WireAttachmentRef2 empty_ref{};
        empty_ref.attachment = VK_ATTACHMENT_UNUSED;
        REQUIRE(w.write_pod(empty_ref));
        REQUIRE(w.write_pod<uint32_t>(0u)); // has_ds_resolve
        REQUIRE(w.write_pod<uint32_t>(0u)); // depth_resolve_mode
        REQUIRE(w.write_pod<uint32_t>(0u)); // stencil_resolve_mode
        REQUIRE(w.write_pod(empty_ref));
        REQUIRE(w.write_pod<uint64_t>(0ULL)); // preserve
        REQUIRE(w.write_pod<uint64_t>(0ULL)); // deps
        REQUIRE(w.write_pod<uint64_t>(0ULL)); // correlatedViewMasks
        const auto rh = w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateRenderPass2, 1ULL), rr);
        dec.destroy_all();
        return rh.vk_result;
    };

    // Combined D32_SFLOAT_S8_UINT with UNDEFINED initialLayout + stencil LOAD rejected even with pNext stencil layout.
    REQUIRE(run_rp2(
                VK_FORMAT_D32_SFLOAT_S8_UINT, VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL, VK_ATTACHMENT_LOAD_OP_CLEAR,
                VK_ATTACHMENT_LOAD_OP_LOAD, 1u, VK_IMAGE_LAYOUT_STENCIL_ATTACHMENT_OPTIMAL,
                VK_IMAGE_LAYOUT_STENCIL_ATTACHMENT_OPTIMAL) == VK_ERROR_INITIALIZATION_FAILED);
    // Stencil-only S8_UINT with UNDEFINED initialLayout + stencil LOAD rejected even with pNext stencil layout.
    REQUIRE(run_rp2(
                VK_FORMAT_S8_UINT, VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_STENCIL_ATTACHMENT_OPTIMAL, VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                VK_ATTACHMENT_LOAD_OP_LOAD, 1u, VK_IMAGE_LAYOUT_STENCIL_ATTACHMENT_OPTIMAL,
                VK_IMAGE_LAYOUT_STENCIL_ATTACHMENT_OPTIMAL) == VK_ERROR_INITIALIZATION_FAILED);
    // Non-UNDEFINED depth initialLayout + non-UNDEFINED stencilInitialLayout + stencil LOAD accepted.
    REQUIRE(run_rp2(
                VK_FORMAT_D32_SFLOAT_S8_UINT, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
                VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL, VK_ATTACHMENT_LOAD_OP_CLEAR,
                VK_ATTACHMENT_LOAD_OP_LOAD, 1u, VK_IMAGE_LAYOUT_STENCIL_ATTACHMENT_OPTIMAL,
                VK_IMAGE_LAYOUT_STENCIL_ATTACHMENT_OPTIMAL) == VK_SUCCESS);
    // UNDEFINED initialLayout + stencil CLEAR accepted.
    REQUIRE(run_rp2(
                VK_FORMAT_D32_SFLOAT_S8_UINT, VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL, VK_ATTACHMENT_LOAD_OP_CLEAR,
                VK_ATTACHMENT_LOAD_OP_CLEAR, 1u, VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_STENCIL_ATTACHMENT_OPTIMAL) == VK_SUCCESS);

    REQUIRE(live_handles.load(std::memory_order_acquire) == 0u);
    REQUIRE(reg->global_handles.load(std::memory_order_acquire) == 0u);
}

TEST_CASE("S6.3 Oracle triage hardening: SPIR-V interfaces, pipelines, RP/FB, buffer views, secondary clear bounds",
          "[gfx][vulkan][drawstate]") {
    W2MockState state{};
    g_w2_mock = &state;
    auto mock_vk = make_w2_mock_dispatch();
    static std::atomic<uint32_t> s_dispatch_base_calls{0u};
    static std::atomic<uint32_t> s_clear_att_calls{0u};
    static std::atomic<uint32_t> s_exec_cmd_calls{0u};
    static std::atomic<uint32_t> s_wait_ev2_calls{0u};
    static std::atomic<uint32_t> s_get_qp_calls{0u};
    s_dispatch_base_calls.store(0u, std::memory_order_release);
    s_clear_att_calls.store(0u, std::memory_order_release);
    s_exec_cmd_calls.store(0u, std::memory_order_release);
    s_wait_ev2_calls.store(0u, std::memory_order_release);
    s_get_qp_calls.store(0u, std::memory_order_release);
    mock_vk.vkGetQueryPoolResults =
        [](VkDevice, VkQueryPool, uint32_t, uint32_t, size_t data_size, void* data, VkDeviceSize, VkQueryResultFlags) {
            s_get_qp_calls.fetch_add(1u, std::memory_order_acq_rel);
            if (data != nullptr && data_size > 0u) {
                std::memset(data, 0, data_size);
            }
            return VK_SUCCESS;
        };
    mock_vk.vkCmdBeginQuery = [](VkCommandBuffer, VkQueryPool, uint32_t, VkQueryControlFlags) {};
    mock_vk.vkCmdEndQuery = [](VkCommandBuffer, VkQueryPool, uint32_t) {};
    mock_vk.vkCmdCopyQueryPoolResults =
        [](VkCommandBuffer, VkQueryPool, uint32_t, uint32_t, VkBuffer, VkDeviceSize, VkDeviceSize, VkQueryResultFlags) {};
    mock_vk.vkCmdDrawIndirect = [](VkCommandBuffer, VkBuffer, VkDeviceSize, uint32_t, uint32_t) {};
    mock_vk.vkCmdDispatchIndirect = [](VkCommandBuffer, VkBuffer, VkDeviceSize) {};
    mock_vk.vkCreateEvent = [](VkDevice, const VkEventCreateInfo*, const VkAllocationCallbacks*, VkEvent* out) {
        *out = w2_alloc_handle<VkEvent>();
        return VK_SUCCESS;
    };
    mock_vk.vkDestroyEvent = [](VkDevice, VkEvent, const VkAllocationCallbacks*) {};
    mock_vk.vkCmdSetEvent2 = [](VkCommandBuffer, VkEvent, const VkDependencyInfo*) {};
    mock_vk.vkCmdWaitEvents2 = [](VkCommandBuffer, uint32_t, const VkEvent*, const VkDependencyInfo*) {
        s_wait_ev2_calls.fetch_add(1u, std::memory_order_acq_rel);
    };
    mock_vk.vkCmdDispatchBase = [](VkCommandBuffer, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) {
        s_dispatch_base_calls.fetch_add(1u, std::memory_order_acq_rel);
    };
    mock_vk.vkCmdClearAttachments = [](VkCommandBuffer, uint32_t, const VkClearAttachment*, uint32_t,
                                       const VkClearRect*) {
        s_clear_att_calls.fetch_add(1u, std::memory_order_acq_rel);
    };
    mock_vk.vkCmdExecuteCommands = [](VkCommandBuffer, uint32_t, const VkCommandBuffer*) {
        s_exec_cmd_calls.fetch_add(1u, std::memory_order_acq_rel);
    };
    mock_vk.vkGetPhysicalDeviceFormatProperties = [](VkPhysicalDevice, VkFormat fmt, VkFormatProperties* out) {
        *out = VkFormatProperties{};
        if (fmt == VK_FORMAT_R8G8B8A8_UNORM) {
            out->optimalTilingFeatures =
                VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
                VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
        } else if (fmt == VK_FORMAT_R32G32B32A32_SFLOAT) {
            out->bufferFeatures =
                VK_FORMAT_FEATURE_UNIFORM_TEXEL_BUFFER_BIT | VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT;
        }
    };

    auto reg = std::make_shared<qiv::gfx::VulkanSessionRegistry>();
    std::atomic<uint32_t> live_handles{0u};

    auto make_svc = [&]() {
        qiv::gfx::VulkanHostServices svc{};
        svc.physical_device = reinterpret_cast<VkPhysicalDevice>(static_cast<uintptr_t>(0x6100u));
        svc.device = reinterpret_cast<VkDevice>(static_cast<uintptr_t>(0x6101u));
        svc.queue = reinterpret_cast<VkQueue>(static_cast<uintptr_t>(0x6102u));
        svc.vk = &mock_vk;
        svc.device_local_type_index = 0u;
        svc.host_coherent_type_index = 1u;
        svc.device_local_type_mask = 1u;
        svc.host_coherent_type_mask = 2u;
        svc.memory_properties.memoryTypeCount = 2u;
        svc.memory_properties.memoryTypes[0].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
        svc.memory_properties.memoryTypes[1].propertyFlags =
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        svc.live_vk_handles = &live_handles;
        svc.session_registry = reg;
        svc.host_caps.api_version = VK_API_VERSION_1_2;
        svc.host_caps.feature_bits = qiv::gfx::kVkFeatDepthBounds;
        svc.host_caps.vk12_feature_bits = qiv::gfx::kVk12FeatHostQueryReset;
        svc.host_caps.max_vertex_input_bindings = 32u;
        svc.host_caps.max_framebuffer_width = 4096u;
        svc.host_caps.max_framebuffer_height = 4096u;
        svc.has_device_limits = true;
        svc.device_limits.maxVertexInputBindings = 32u;
        svc.device_limits.maxVertexInputAttributes = 32u;
        svc.device_limits.maxVertexInputBindingStride = 2048u;
        svc.device_limits.maxVertexInputAttributeOffset = 2047u;
        svc.device_limits.maxVertexOutputComponents = 64u;
        svc.device_limits.maxFragmentInputComponents = 64u;
        svc.device_limits.maxFragmentOutputAttachments = 8u;
        svc.device_limits.maxColorAttachments = 8u;
        svc.device_limits.maxFramebufferWidth = 4096u;
        svc.device_limits.maxFramebufferHeight = 4096u;
        svc.device_limits.maxFramebufferLayers = 64u;
        svc.device_limits.maxViewports = 1u;
        svc.device_limits.maxViewportDimensions[0] = 4096u;
        svc.device_limits.maxViewportDimensions[1] = 4096u;
        svc.device_limits.viewportBoundsRange[0] = -8192.0f;
        svc.device_limits.viewportBoundsRange[1] = 8191.0f;
        svc.device_limits.minTexelBufferOffsetAlignment = 64u;
        svc.device_limits.maxTexelBufferElements = 65536u;
        svc.device_limits.maxComputeWorkGroupCount[0] = 65535u;
        svc.device_limits.maxComputeWorkGroupCount[1] = 65535u;
        svc.device_limits.maxComputeWorkGroupCount[2] = 65535u;
        svc.device_limits.maxDrawIndirectCount = 16u;
        svc.device_limits.maxComputeWorkGroupSize[0] = 1024u;
        svc.device_limits.maxComputeWorkGroupSize[1] = 1024u;
        svc.device_limits.maxComputeWorkGroupSize[2] = 64u;
        svc.device_limits.maxComputeWorkGroupInvocations = 1024u;
        svc.extended_dynamic_state_enabled = true;
        svc.inline_uniform_block_enabled = true;
        return svc;
    };

    auto make_vs_out_vec4 = [](uint32_t loc) -> std::vector<uint32_t> {
        return {
            0x07230203u, 0x00010000u, 0x00000000u, 10u, 0u,
            (2u << 16) | 17u, 1u,
            (3u << 16) | 14u, 0u, 1u,
            (6u << 16) | 15u, 0u, 4u, 0x6E69616Du, 0u, 9u,
            (4u << 16) | 71u, 9u, 30u, loc,
            (2u << 16) | 19u, 1u,
            (3u << 16) | 33u, 2u, 1u,
            (3u << 16) | 22u, 6u, 32u,
            (4u << 16) | 23u, 7u, 6u, 4u,
            (4u << 16) | 32u, 8u, 3u, 7u,
            (4u << 16) | 59u, 8u, 9u, 3u,
            (5u << 16) | 54u, 1u, 4u, 0u, 2u,
            (2u << 16) | 248u, 3u,
            (1u << 16) | 253u,
            (1u << 16) | 56u,
        };
    };

    auto make_fs_in_vec4 = [](uint32_t loc) -> std::vector<uint32_t> {
        return {
            0x07230203u, 0x00010000u, 0x00000000u, 10u, 0u,
            (2u << 16) | 17u, 1u,
            (3u << 16) | 14u, 0u, 1u,
            (6u << 16) | 15u, 4u, 4u, 0x6E69616Du, 0u, 9u,
            (3u << 16) | 16u, 4u, 7u,
            (4u << 16) | 71u, 9u, 30u, loc,
            (2u << 16) | 19u, 1u,
            (3u << 16) | 33u, 2u, 1u,
            (3u << 16) | 22u, 6u, 32u,
            (4u << 16) | 23u, 7u, 6u, 4u,
            (4u << 16) | 32u, 8u, 1u, 7u,
            (4u << 16) | 59u, 8u, 9u, 1u,
            (5u << 16) | 54u, 1u, 4u, 0u, 2u,
            (2u << 16) | 248u, 3u,
            (1u << 16) | 253u,
            (1u << 16) | 56u,
        };
    };

    // 1. SPIR-V Location out of device limits (Finding #29: VUID-RuntimeSpirv-Location-06272).
    {
        qiv::gfx::VulkanWireDecoder dec(make_svc());
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto bad_vs = make_vs_out_vec4(20u); // 20*4 + 4 = 84 > maxVertexOutputComponents(64)
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_bytes(reinterpret_cast<const uint8_t*>(bad_vs.data()), bad_vs.size() * sizeof(uint32_t)));
        REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateShaderModule, 1ULL), rr).vk_result ==
                VK_ERROR_INITIALIZATION_FAILED);
        REQUIRE(dec.session_poisoned());
        dec.destroy_all();
    }

    // 2. Graphics pipeline viewport bounds (#30), dynamic depth bounds (#39), cross-stage SPIR-V linkage (#42).
    {
        auto run_gfx_case = [&](uint32_t vs_loc, uint32_t fs_loc, float vp_y, bool dyn_db_en, float min_db,
                                float max_db) {
            qiv::gfx::VulkanWireDecoder dec(make_svc());
            uint64_t seq = 1ULL;
            std::optional<qiv::gfx::VkWireReader> rr;
            uint64_t rp_id = 0ULL;
            {
                qiv::gfx::VkWireWriter w;
                REQUIRE(w.write_pod<uint32_t>(0u));
                REQUIRE(w.write_array<qiv::gfx::vk_wire::WireAttachmentDescription>(nullptr, 0u));
                REQUIRE(w.write_pod<uint32_t>(1u));
                REQUIRE(w.write_pod<uint32_t>(0u));
                REQUIRE(w.write_pod<uint32_t>(VK_PIPELINE_BIND_POINT_GRAPHICS));
                REQUIRE(w.write_array<qiv::gfx::vk_wire::WireAttachmentRef>(nullptr, 0u));
                REQUIRE(w.write_array<qiv::gfx::vk_wire::WireAttachmentRef>(nullptr, 0u));
                REQUIRE(w.write_array<qiv::gfx::vk_wire::WireAttachmentRef>(nullptr, 0u));
                REQUIRE(w.write_pod<uint32_t>(0u));
                REQUIRE(w.write_pod(qiv::gfx::vk_wire::WireAttachmentRef{VK_ATTACHMENT_UNUSED, 0u}));
                REQUIRE(w.write_array<uint32_t>(nullptr, 0u));
                REQUIRE(w.write_array<qiv::gfx::vk_wire::WireSubpassDependency>(nullptr, 0u));
                REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateRenderPass, seq++), rr).vk_result ==
                        VK_SUCCESS);
                REQUIRE(rr->read_pod(rp_id));
            }
            uint64_t pl_id = 0ULL;
            {
                qiv::gfx::VkWireWriter w;
                REQUIRE(w.write_pod<uint32_t>(0u));
                REQUIRE(w.write_array<uint64_t>(nullptr, 0u));
                REQUIRE(w.write_array<qiv::gfx::vk_wire::WirePushConstantRange>(nullptr, 0u));
                REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreatePipelineLayout, seq++), rr).vk_result ==
                        VK_SUCCESS);
                REQUIRE(rr->read_pod(pl_id));
            }
            const uint64_t vs = w2_create_shader_mod(dec, seq, make_vs_out_vec4(vs_loc));
            const uint64_t fs = w2_create_shader_mod(dec, seq, make_fs_in_vec4(fs_loc));

            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint64_t>(0ULL));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(2u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(VK_SHADER_STAGE_VERTEX_BIT));
            REQUIRE(w.write_pod<uint64_t>(vs));
            REQUIRE(w.write_string("main"));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(VK_SHADER_STAGE_FRAGMENT_BIT));
            REQUIRE(w.write_pod<uint64_t>(fs));
            REQUIRE(w.write_string("main"));
            REQUIRE(w.write_pod<uint32_t>(0u));
            // VertexInput
            REQUIRE(w.write_pod<uint8_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_array<qiv::gfx::vk_wire::WireVertexInputBinding>(nullptr, 0u));
            REQUIRE(w.write_array<qiv::gfx::vk_wire::WireVertexInputAttribute>(nullptr, 0u));
            // InputAssembly
            REQUIRE(w.write_pod<uint8_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST));
            REQUIRE(w.write_pod<uint32_t>(0u));
            // Tessellation
            REQUIRE(w.write_pod<uint8_t>(0u));
            // Viewport
            REQUIRE(w.write_pod<uint8_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            qiv::gfx::vk_wire::WireViewport vp{0.0f, vp_y, 64.0f, 64.0f, 0.0f, 1.0f};
            REQUIRE(w.write_array(&vp, 1u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            qiv::gfx::vk_wire::WireRect2D sc{0, 0, 64u, 64u};
            REQUIRE(w.write_array(&sc, 1u));
            // Rasterization
            REQUIRE(w.write_pod<uint8_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(VK_POLYGON_MODE_FILL));
            REQUIRE(w.write_pod<uint32_t>(VK_CULL_MODE_NONE));
            REQUIRE(w.write_pod<uint32_t>(VK_FRONT_FACE_COUNTER_CLOCKWISE));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<float>(0.0f));
            REQUIRE(w.write_pod<float>(0.0f));
            REQUIRE(w.write_pod<float>(0.0f));
            REQUIRE(w.write_pod<float>(1.0f));
            // Multisample
            REQUIRE(w.write_pod<uint8_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(VK_SAMPLE_COUNT_1_BIT));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<float>(0.0f));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_array<uint32_t>(nullptr, 0u));
            // DepthStencil
            REQUIRE(w.write_pod<uint8_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(VK_COMPARE_OP_ALWAYS));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            qiv::gfx::vk_wire::WireStencilOpState sop{};
            REQUIRE(w.write_pod(sop));
            REQUIRE(w.write_pod(sop));
            REQUIRE(w.write_pod<float>(min_db));
            REQUIRE(w.write_pod<float>(max_db));
            // ColorBlend
            REQUIRE(w.write_pod<uint8_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(VK_LOGIC_OP_COPY));
            REQUIRE(w.write_array<qiv::gfx::vk_wire::WireColorBlendAttachment>(nullptr, 0u));
            for (int c = 0; c < 4; ++c) {
                REQUIRE(w.write_pod<float>(0.0f));
            }
            // DynamicState
            if (dyn_db_en) {
                REQUIRE(w.write_pod<uint8_t>(1u));
                REQUIRE(w.write_pod<uint32_t>(0u));
                const uint32_t ds = static_cast<uint32_t>(VK_DYNAMIC_STATE_DEPTH_BOUNDS_TEST_ENABLE);
                REQUIRE(w.write_array(&ds, 1u));
            } else {
                REQUIRE(w.write_pod<uint8_t>(0u));
            }
            REQUIRE(w.write_pod<uint64_t>(pl_id));
            REQUIRE(w.write_pod<uint64_t>(rp_id));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint64_t>(0ULL));
            REQUIRE(w.write_pod<int32_t>(-1));
            REQUIRE(w.write_pod<uint8_t>(0u));
            const auto res = w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateGraphicsPipelines, seq++), rr).vk_result;
            dec.destroy_all();
            return res;
        };

        REQUIRE(run_gfx_case(0u, 0u, 0.0f, true, 0.0f, 1.0f) == VK_SUCCESS);
        REQUIRE(run_gfx_case(0u, 0u, -9000.0f, false, 0.0f, 1.0f) == VK_ERROR_INITIALIZATION_FAILED);
        REQUIRE(run_gfx_case(0u, 1u, 0.0f, false, 0.0f, 1.0f) == VK_ERROR_INITIALIZATION_FAILED);
        REQUIRE(run_gfx_case(0u, 0u, 0.0f, true, 0.8f, 0.2f) == VK_ERROR_INITIALIZATION_FAILED);
    }

    // 3. vkCmdDispatchBase requires VK_PIPELINE_CREATE_DISPATCH_BASE_BIT.
    {
        qiv::gfx::VulkanWireDecoder dec(make_svc());
        uint64_t seq = 1ULL;
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto fx = w2_setup_draw_state_fixture(dec, seq);

        auto create_cpipe = [&](uint32_t pipe_flags) {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint64_t>(0ULL));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(pipe_flags));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(VK_SHADER_STAGE_COMPUTE_BIT));
            REQUIRE(w.write_pod<uint64_t>(fx.cs_id));
            REQUIRE(w.write_string("main"));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint64_t>(fx.pl_id));
            REQUIRE(w.write_pod<uint64_t>(0ULL));
            REQUIRE(w.write_pod<int32_t>(-1));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateComputePipelines, seq++), rr).vk_result ==
                    VK_SUCCESS);
            const auto ids = rr->read_array<uint64_t>(4u);
            REQUIRE(ids.has_value());
            return (*ids)[0];
        };
        const uint64_t cpipe_allow = create_cpipe(VK_PIPELINE_CREATE_DISPATCH_BASE_BIT);
        {
            qiv::vk::QivVkCmdRecorder rec;
            REQUIRE(rec.begin(0u, nullptr));
            rec.cmd_bind_pipeline(VK_PIPELINE_BIND_POINT_COMPUTE, reinterpret_cast<VkPipeline>(cpipe_allow));
            rec.cmd_dispatch_base(1u, 0u, 0u, 1u, 1u, 1u);
            REQUIRE(rec.end());
            const uint32_t before = s_dispatch_base_calls.load(std::memory_order_acquire);
            REQUIRE(w2_dispatch(dec, rec.build_blob_packet(fx.cb_id, seq++), rr).vk_result == VK_SUCCESS);
            REQUIRE(s_dispatch_base_calls.load(std::memory_order_acquire) == before + 1u);
        }
        {
            qiv::vk::QivVkCmdRecorder rec;
            REQUIRE(rec.begin(0u, nullptr));
            rec.cmd_bind_pipeline(VK_PIPELINE_BIND_POINT_COMPUTE, reinterpret_cast<VkPipeline>(fx.cpipe_id));
            rec.cmd_dispatch_base(1u, 0u, 0u, 1u, 1u, 1u);
            REQUIRE(rec.end());
            const uint32_t before = s_dispatch_base_calls.load(std::memory_order_acquire);
            REQUIRE(w2_dispatch(dec, rec.build_blob_packet(fx.cb_id, seq++), rr).vk_result ==
                    VK_ERROR_INITIALIZATION_FAILED);
            REQUIRE(dec.session_poisoned());
            REQUIRE(s_dispatch_base_calls.load(std::memory_order_acquire) == before);
        }
        dec.destroy_all();
    }

    // 4. BufferView texel alignment (#34), DescriptorPool inline UB count (#36),
    //    SubpassDependency stage/access & self-dep (#33, #37), Framebuffer image usage (#44).
    {
        qiv::gfx::VulkanWireDecoder dec(make_svc());
        uint64_t seq = 1ULL;
        std::optional<qiv::gfx::VkWireReader> rr;
        const uint64_t buf_id = w2_create_bound_buffer(dec, seq, 256ULL);
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(VK_FORMAT_R32G32B32A32_SFLOAT));
            REQUIRE(w.write_pod<uint64_t>(buf_id));
            REQUIRE(w.write_pod<uint64_t>(64ULL));
            REQUIRE(w.write_pod<uint64_t>(64ULL));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateBufferView, seq++), rr).vk_result == VK_SUCCESS);
        }
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(VK_FORMAT_R32G32B32A32_SFLOAT));
            REQUIRE(w.write_pod<uint64_t>(buf_id));
            REQUIRE(w.write_pod<uint64_t>(64ULL));
            REQUIRE(w.write_pod<uint64_t>(10ULL));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateBufferView, seq++), rr).vk_result ==
                    VK_ERROR_INITIALIZATION_FAILED);
        }
        dec.destroy_all();

        qiv::gfx::VulkanWireDecoder dec_dp(make_svc());
        uint64_t seq_dp = 1ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(4u));
            REQUIRE(w.write_pod<uint32_t>(2u)); // max_inline_blocks == 2 -> succeeds
            const qiv::gfx::vk_wire::WireDescriptorPoolSize ps{
                static_cast<uint32_t>(VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK), 16u};
            REQUIRE(w.write_array(&ps, 1u));
            REQUIRE(w2_dispatch(dec_dp, w.finish_packet(QIV_VK_OP_vkCreateDescriptorPool, seq_dp++), rr).vk_result ==
                    VK_SUCCESS);
        }
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(4u));
            REQUIRE(w.write_pod<uint32_t>(0u)); // max_inline_blocks == 0 -> rejected (09424)
            const qiv::gfx::vk_wire::WireDescriptorPoolSize ps{
                static_cast<uint32_t>(VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK), 16u};
            REQUIRE(w.write_array(&ps, 1u));
            REQUIRE(w2_dispatch(dec_dp, w.finish_packet(QIV_VK_OP_vkCreateDescriptorPool, seq_dp++), rr).vk_result ==
                    VK_ERROR_INITIALIZATION_FAILED);
        }
        dec_dp.destroy_all();

        auto run_rp_dep = [&](uint32_t src_sp, uint32_t dst_sp, uint32_t src_st, uint32_t dst_st,
                              uint32_t src_acc, uint32_t dst_acc, uint32_t dep_flags) {
            qiv::gfx::VulkanWireDecoder d(make_svc());
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_array<qiv::gfx::vk_wire::WireAttachmentDescription>(nullptr, 0u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(VK_PIPELINE_BIND_POINT_GRAPHICS));
            REQUIRE(w.write_array<qiv::gfx::vk_wire::WireAttachmentRef>(nullptr, 0u));
            REQUIRE(w.write_array<qiv::gfx::vk_wire::WireAttachmentRef>(nullptr, 0u));
            REQUIRE(w.write_array<qiv::gfx::vk_wire::WireAttachmentRef>(nullptr, 0u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod(qiv::gfx::vk_wire::WireAttachmentRef{VK_ATTACHMENT_UNUSED, 0u}));
            REQUIRE(w.write_array<uint32_t>(nullptr, 0u));
            const qiv::gfx::vk_wire::WireSubpassDependency dep{
                src_sp, dst_sp, src_st, dst_st, src_acc, dst_acc, dep_flags};
            REQUIRE(w.write_array(&dep, 1u));
            const auto rh = w2_dispatch(d, w.finish_packet(QIV_VK_OP_vkCreateRenderPass, 1ULL), rr);
            d.destroy_all();
            return rh.vk_result;
        };
        REQUIRE(run_rp_dep(0u, 0u, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_VERTEX_SHADER_BIT,
                           0u, 0u, VK_DEPENDENCY_BY_REGION_BIT) == VK_ERROR_INITIALIZATION_FAILED);
        REQUIRE(run_rp_dep(0u, 0u, VK_PIPELINE_STAGE_VERTEX_SHADER_BIT, VK_PIPELINE_STAGE_VERTEX_SHADER_BIT,
                           0u, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, 0u) == VK_ERROR_INITIALIZATION_FAILED);
        REQUIRE(run_rp_dep(0u, 0u, 0u, VK_PIPELINE_STAGE_VERTEX_SHADER_BIT, 0u, 0u, 0u) ==
                VK_ERROR_INITIALIZATION_FAILED);
        REQUIRE(run_rp_dep(0u, 0u, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                           VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                           VK_ACCESS_COLOR_ATTACHMENT_READ_BIT, VK_DEPENDENCY_BY_REGION_BIT) == VK_SUCCESS);

        // 4e. QueryPool PIPELINE_STATISTICS with pipelineStatistics == 0 rejected (Finding #45: VUID-09534).
        {
            auto qp_svc = make_svc();
            qp_svc.host_caps.feature_bits |= qiv::gfx::kVkFeatPipelineStatisticsQuery;
            qiv::gfx::VulkanWireDecoder dec_qp(qp_svc);
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(VK_QUERY_TYPE_PIPELINE_STATISTICS));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(0u)); // pipelineStatistics == 0
            REQUIRE(w2_dispatch(dec_qp, w.finish_packet(QIV_VK_OP_vkCreateQueryPool, 1ULL), rr).vk_result ==
                    VK_ERROR_INITIALIZATION_FAILED);
            REQUIRE(dec_qp.session_poisoned());
            dec_qp.destroy_all();
        }

        // Framebuffer attachment usage mismatch (Finding #44: VUID-VkFramebufferCreateInfo-pAttachments-00877).
        qiv::gfx::VulkanWireDecoder dec_fb(make_svc());
        uint64_t seq_fb = 1ULL;
        uint64_t rp_color = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            const qiv::gfx::vk_wire::WireAttachmentDescription att{
                0u, VK_FORMAT_R8G8B8A8_UNORM, VK_SAMPLE_COUNT_1_BIT,
                VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE,
                VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE,
                VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
            REQUIRE(w.write_array(&att, 1u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(VK_PIPELINE_BIND_POINT_GRAPHICS));
            REQUIRE(w.write_array<qiv::gfx::vk_wire::WireAttachmentRef>(nullptr, 0u));
            const qiv::gfx::vk_wire::WireAttachmentRef cref{0u, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
            REQUIRE(w.write_array(&cref, 1u));
            REQUIRE(w.write_array<qiv::gfx::vk_wire::WireAttachmentRef>(nullptr, 0u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod(qiv::gfx::vk_wire::WireAttachmentRef{VK_ATTACHMENT_UNUSED, 0u}));
            REQUIRE(w.write_array<uint32_t>(nullptr, 0u));
            REQUIRE(w.write_array<qiv::gfx::vk_wire::WireSubpassDependency>(nullptr, 0u));
            REQUIRE(w2_dispatch(dec_fb, w.finish_packet(QIV_VK_OP_vkCreateRenderPass, seq_fb++), rr).vk_result ==
                    VK_SUCCESS);
            REQUIRE(rr->read_pod(rp_color));
        }
        auto create_bound_img_view = [&](uint32_t usage) {
            uint64_t img_id = 0ULL;
            {
                qiv::gfx::VkWireWriter w;
                REQUIRE(w.write_pod<uint32_t>(0u));
                REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_TYPE_2D));
                REQUIRE(w.write_pod<uint32_t>(VK_FORMAT_R8G8B8A8_UNORM));
                REQUIRE(w.write_pod<uint32_t>(64u));
                REQUIRE(w.write_pod<uint32_t>(64u));
                REQUIRE(w.write_pod<uint32_t>(1u));
                REQUIRE(w.write_pod<uint32_t>(1u));
                REQUIRE(w.write_pod<uint32_t>(1u));
                REQUIRE(w.write_pod<uint32_t>(VK_SAMPLE_COUNT_1_BIT));
                REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_TILING_OPTIMAL));
                REQUIRE(w.write_pod<uint32_t>(usage));
                REQUIRE(w.write_pod<uint32_t>(VK_SHARING_MODE_EXCLUSIVE));
                REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_LAYOUT_UNDEFINED));
                REQUIRE(w.write_pod<uint32_t>(0u));
                REQUIRE(w2_dispatch(dec_fb, w.finish_packet(QIV_VK_OP_vkCreateImage, seq_fb++), rr).vk_result ==
                        VK_SUCCESS);
                REQUIRE(rr->read_pod(img_id));
            }
            uint64_t mem_id = 0ULL;
            {
                qiv::gfx::VkWireWriter w;
                REQUIRE(w.write_pod<uint64_t>(65536ULL));
                REQUIRE(w.write_pod<uint32_t>(0u));
                REQUIRE(w.write_pod<uint32_t>(0u));
                REQUIRE(w.write_pod<uint64_t>(0ULL));
                REQUIRE(w2_dispatch(dec_fb, w.finish_packet(QIV_VK_OP_vkAllocateMemory, seq_fb++), rr).vk_result ==
                        VK_SUCCESS);
                REQUIRE(rr->read_pod(mem_id));
            }
            {
                qiv::gfx::VkWireWriter w;
                REQUIRE(w.write_pod<uint64_t>(img_id));
                REQUIRE(w.write_pod<uint64_t>(mem_id));
                REQUIRE(w.write_pod<uint64_t>(0ULL));
                REQUIRE(w2_dispatch(dec_fb, w.finish_packet(QIV_VK_OP_vkBindImageMemory, seq_fb++), rr).vk_result ==
                        VK_SUCCESS);
            }
            uint64_t iv_id = 0ULL;
            {
                qiv::gfx::VkWireWriter w;
                REQUIRE(w.write_pod<uint32_t>(0u));
                REQUIRE(w.write_pod<uint64_t>(img_id));
                REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_VIEW_TYPE_2D));
                REQUIRE(w.write_pod<uint32_t>(VK_FORMAT_R8G8B8A8_UNORM));
                REQUIRE(w.write_pod<uint32_t>(VK_COMPONENT_SWIZZLE_IDENTITY));
                REQUIRE(w.write_pod<uint32_t>(VK_COMPONENT_SWIZZLE_IDENTITY));
                REQUIRE(w.write_pod<uint32_t>(VK_COMPONENT_SWIZZLE_IDENTITY));
                REQUIRE(w.write_pod<uint32_t>(VK_COMPONENT_SWIZZLE_IDENTITY));
                const qiv::gfx::vk_wire::WireImageSubresourceRange sr{VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
                REQUIRE(w.write_pod(sr));
                REQUIRE(w2_dispatch(dec_fb, w.finish_packet(QIV_VK_OP_vkCreateImageView, seq_fb++), rr).vk_result ==
                        VK_SUCCESS);
                REQUIRE(rr->read_pod(iv_id));
            }
            return iv_id;
        };
        const uint64_t iv_ok = create_bound_img_view(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
        const uint64_t iv_bad = create_bound_img_view(
            VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint64_t>(rp_color));
            REQUIRE(w.write_pod<uint32_t>(64u));
            REQUIRE(w.write_pod<uint32_t>(64u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_array(&iv_ok, 1u));
            REQUIRE(w2_dispatch(dec_fb, w.finish_packet(QIV_VK_OP_vkCreateFramebuffer, seq_fb++), rr).vk_result ==
                    VK_SUCCESS);
        }
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint64_t>(rp_color));
            REQUIRE(w.write_pod<uint32_t>(64u));
            REQUIRE(w.write_pod<uint32_t>(64u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_array(&iv_bad, 1u));
            REQUIRE(w2_dispatch(dec_fb, w.finish_packet(QIV_VK_OP_vkCreateFramebuffer, seq_fb++), rr).vk_result ==
                    VK_ERROR_INITIALIZATION_FAILED);
            REQUIRE(dec_fb.session_poisoned());
        }
        dec_fb.destroy_all();
    }

    // 5. Secondary CB vkCmdClearAttachments rect bounds checked at vkCmdExecuteCommands (Finding #43).
    {
        qiv::gfx::VulkanWireDecoder dec(make_svc());
        uint64_t seq = 1ULL;
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto fx = w2_setup_draw_state_fixture(dec, seq);

        VkCommandBufferInheritanceInfo inh{};
        inh.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO;
        inh.renderPass = reinterpret_cast<VkRenderPass>(static_cast<uintptr_t>(fx.rp_id));
        inh.subpass = 0u;
        VkClearAttachment ca{};
        ca.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
        ca.clearValue.depthStencil = {1.0f, 0u};

        {
            qiv::vk::QivVkCmdRecorder srec;
            REQUIRE(srec.begin(VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT, &inh));
            VkClearRect cr{{{0, 0}, {64u, 64u}}, 0u, 1u};
            srec.cmd_clear_attachments(1u, &ca, 1u, &cr);
            REQUIRE(srec.end());
            REQUIRE(w2_dispatch(dec, srec.build_blob_packet(fx.sec_cb_id, seq++), rr).vk_result == VK_SUCCESS);

            qiv::vk::QivVkCmdRecorder prec;
            REQUIRE(prec.begin(0u, nullptr));
            VkRenderPassBeginInfo bi{};
            bi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
            bi.renderPass = reinterpret_cast<VkRenderPass>(static_cast<uintptr_t>(fx.rp_id));
            bi.framebuffer = reinterpret_cast<VkFramebuffer>(static_cast<uintptr_t>(fx.fb_id));
            bi.renderArea = {{0, 0}, {64u, 64u}};
            prec.cmd_begin_render_pass(&bi, VK_SUBPASS_CONTENTS_SECONDARY_COMMAND_BUFFERS);
            const VkCommandBuffer sec_h = reinterpret_cast<VkCommandBuffer>(static_cast<uintptr_t>(fx.sec_cb_id));
            prec.cmd_execute_commands(1u, &sec_h);
            prec.cmd_end_render_pass();
            REQUIRE(prec.end());
            const uint32_t exec_before = s_exec_cmd_calls.load(std::memory_order_acquire);
            REQUIRE(w2_dispatch(dec, prec.build_blob_packet(fx.cb_id, seq++), rr).vk_result == VK_SUCCESS);
            REQUIRE(s_exec_cmd_calls.load(std::memory_order_acquire) == exec_before + 1u);
        }

        {
            qiv::vk::QivVkCmdRecorder srec;
            REQUIRE(srec.begin(VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT, &inh));
            VkClearRect cr{{{0, 128}, {16u, 16u}}, 0u, 1u};
            srec.cmd_clear_attachments(1u, &ca, 1u, &cr);
            REQUIRE(srec.end());
            REQUIRE(w2_dispatch(dec, srec.build_blob_packet(fx.sec_cb_id, seq++), rr).vk_result == VK_SUCCESS);

            qiv::vk::QivVkCmdRecorder prec;
            REQUIRE(prec.begin(0u, nullptr));
            VkRenderPassBeginInfo bi{};
            bi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
            bi.renderPass = reinterpret_cast<VkRenderPass>(static_cast<uintptr_t>(fx.rp_id));
            bi.framebuffer = reinterpret_cast<VkFramebuffer>(static_cast<uintptr_t>(fx.fb_id));
            bi.renderArea = {{0, 0}, {64u, 64u}};
            prec.cmd_begin_render_pass(&bi, VK_SUBPASS_CONTENTS_SECONDARY_COMMAND_BUFFERS);
            const VkCommandBuffer sec_h = reinterpret_cast<VkCommandBuffer>(static_cast<uintptr_t>(fx.sec_cb_id));
            prec.cmd_execute_commands(1u, &sec_h);
            prec.cmd_end_render_pass();
            REQUIRE(prec.end());
            const uint32_t exec_before = s_exec_cmd_calls.load(std::memory_order_acquire);
            REQUIRE(w2_dispatch(dec, prec.build_blob_packet(fx.cb_id, seq++), rr).vk_result ==
                    VK_ERROR_INITIALIZATION_FAILED);
            REQUIRE(dec.session_poisoned());
            REQUIRE(s_exec_cmd_calls.load(std::memory_order_acquire) == exec_before);
        }
        dec.destroy_all();

        // 5c. Secondary CB vkCmdClearAttachments out-of-range colorAttachment rejected at record time (Finding #47).
        {
            qiv::gfx::VulkanWireDecoder dec_c(make_svc());
            uint64_t seq_c = 1ULL;
            const auto fxc = w2_setup_draw_state_fixture(dec_c, seq_c);
            VkCommandBufferInheritanceInfo inhc{};
            inhc.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO;
            inhc.renderPass = reinterpret_cast<VkRenderPass>(static_cast<uintptr_t>(fxc.rp_id));
            inhc.subpass = 0u;
            qiv::vk::QivVkCmdRecorder srec;
            REQUIRE(srec.begin(VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT, &inhc));
            VkClearAttachment bad_ca{};
            bad_ca.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            bad_ca.colorAttachment = 0u; // rp has 0 color attachments
            VkClearRect cr{{{0, 0}, {16u, 16u}}, 0u, 1u};
            srec.cmd_clear_attachments(1u, &bad_ca, 1u, &cr);
            REQUIRE(srec.end());
            const uint32_t clear_before = s_clear_att_calls.load(std::memory_order_acquire);
            REQUIRE(w2_dispatch(dec_c, srec.build_blob_packet(fxc.sec_cb_id, seq_c++), rr).vk_result ==
                    VK_ERROR_INITIALIZATION_FAILED);
            REQUIRE(dec_c.session_poisoned());
            REQUIRE(s_clear_att_calls.load(std::memory_order_acquire) == clear_before);
            dec_c.destroy_all();
        }
    }

    // 6. vkCmdWaitEvents2 must match vkCmdSetEvent2 dependencyInfo (Finding #46: VUID-10788).
    {
        qiv::gfx::VulkanWireDecoder dec(make_svc());
        uint64_t seq = 1ULL;
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto fx = w2_setup_draw_state_fixture(dec, seq);
        uint64_t ev_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateEvent, seq++), rr).vk_result == VK_SUCCESS);
            REQUIRE(rr->read_pod(ev_id));
        }
        const VkEvent ev_h = reinterpret_cast<VkEvent>(static_cast<uintptr_t>(ev_id));
        VkMemoryBarrier2 mb_top{};
        mb_top.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2;
        mb_top.srcStageMask = VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT;
        mb_top.dstStageMask = VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT;
        VkDependencyInfo dep_top{};
        dep_top.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        dep_top.memoryBarrierCount = 1u;
        dep_top.pMemoryBarriers = &mb_top;

        VkMemoryBarrier2 mb_copy = mb_top;
        mb_copy.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
        VkDependencyInfo dep_copy = dep_top;
        dep_copy.pMemoryBarriers = &mb_copy;

        // Matching SetEvent2 + WaitEvents2 succeeds.
        {
            qiv::vk::QivVkCmdRecorder rec;
            REQUIRE(rec.begin(0u, nullptr));
            rec.cmd_set_event2(ev_h, &dep_top);
            rec.cmd_wait_events2(1u, &ev_h, &dep_top);
            REQUIRE(rec.end());
            const uint32_t before = s_wait_ev2_calls.load(std::memory_order_acquire);
            REQUIRE(w2_dispatch(dec, rec.build_blob_packet(fx.cb_id, seq++), rr).vk_result == VK_SUCCESS);
            REQUIRE(s_wait_ev2_calls.load(std::memory_order_acquire) == before + 1u);
        }
        // Mismatched WaitEvents2 srcStageMask rejected before reaching driver.
        {
            qiv::vk::QivVkCmdRecorder rec;
            REQUIRE(rec.begin(0u, nullptr));
            rec.cmd_set_event2(ev_h, &dep_top);
            rec.cmd_wait_events2(1u, &ev_h, &dep_copy);
            REQUIRE(rec.end());
            const uint32_t before = s_wait_ev2_calls.load(std::memory_order_acquire);
            REQUIRE(w2_dispatch(dec, rec.build_blob_packet(fx.cb_id, seq++), rr).vk_result ==
                    VK_ERROR_INITIALIZATION_FAILED);
            REQUIRE(dec.session_poisoned());
            REQUIRE(s_wait_ev2_calls.load(std::memory_order_acquire) == before);
        }
        dec.destroy_all();
    }

    // 7. Excessive draw/dispatch invocation bounds prevent shared-GPU TDR DoS (Finding #48).
    {
        qiv::gfx::VulkanWireDecoder dec(make_svc());
        uint64_t seq = 1ULL;
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto fx = w2_setup_draw_state_fixture(dec, seq);
        {
            qiv::vk::QivVkCmdRecorder rec;
            REQUIRE(rec.begin(0u, nullptr));
            VkRenderPassBeginInfo bi{};
            bi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
            bi.renderPass = reinterpret_cast<VkRenderPass>(static_cast<uintptr_t>(fx.rp_id));
            bi.framebuffer = reinterpret_cast<VkFramebuffer>(static_cast<uintptr_t>(fx.fb_id));
            bi.renderArea = {{0, 0}, {64u, 64u}};
            rec.cmd_begin_render_pass(&bi, VK_SUBPASS_CONTENTS_INLINE);
            rec.cmd_bind_pipeline(VK_PIPELINE_BIND_POINT_GRAPHICS, reinterpret_cast<VkPipeline>(fx.gpipe_novb_id));
            rec.cmd_draw(0xFFFFFF03u, 253u, 0u, 0u);
            rec.cmd_end_render_pass();
            REQUIRE(rec.end());
            const uint32_t before = state.cmd_draw_calls.load(std::memory_order_acquire);
            REQUIRE(w2_dispatch(dec, rec.build_blob_packet(fx.cb_id, seq++), rr).vk_result ==
                    VK_ERROR_INITIALIZATION_FAILED);
            REQUIRE(dec.session_poisoned());
            REQUIRE(state.cmd_draw_calls.load(std::memory_order_acquire) == before);
        }
        dec.destroy_all();

        qiv::gfx::VulkanWireDecoder dec2(make_svc());
        uint64_t seq2 = 1ULL;
        const auto fx2 = w2_setup_draw_state_fixture(dec2, seq2);
        {
            qiv::vk::QivVkCmdRecorder rec;
            REQUIRE(rec.begin(0u, nullptr));
            rec.cmd_bind_pipeline(VK_PIPELINE_BIND_POINT_COMPUTE, reinterpret_cast<VkPipeline>(fx2.cpipe_id));
            rec.cmd_dispatch(4096u, 4096u, 1u); // 16M > 4M cap
            REQUIRE(rec.end());
            const uint32_t before = state.cmd_dispatch_calls.load(std::memory_order_acquire);
            REQUIRE(w2_dispatch(dec2, rec.build_blob_packet(fx2.cb_id, seq2++), rr).vk_result ==
                    VK_ERROR_INITIALIZATION_FAILED);
            REQUIRE(dec2.session_poisoned());
            REQUIRE(state.cmd_dispatch_calls.load(std::memory_order_acquire) == before);
        }
        dec2.destroy_all();
    }

    // 8. QueryPool WAIT_BIT on unwritten/reset queries rejected before blocking host driver (Finding #49).
    {
        auto make_qp_wait_pkt = [](uint64_t qp_id, uint32_t first, uint32_t count, uint64_t& seq) {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint64_t>(qp_id));
            REQUIRE(w.write_pod<uint32_t>(first));
            REQUIRE(w.write_pod<uint32_t>(count));
            REQUIRE(w.write_pod<uint64_t>(uint64_t{count} * 8ULL));
            REQUIRE(w.write_pod<uint64_t>(8ULL));
            REQUIRE(w.write_pod<uint32_t>(VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT));
            return w.finish_packet(QIV_VK_OP_vkGetQueryPoolResults, seq++);
        };
        auto create_ts_qp = [](qiv::gfx::VulkanWireDecoder& dec, uint64_t& seq) {
            std::optional<qiv::gfx::VkWireReader> rr;
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(VK_QUERY_TYPE_TIMESTAMP));
            REQUIRE(w.write_pod<uint32_t>(2u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateQueryPool, seq++), rr).vk_result == VK_SUCCESS);
            uint64_t qp_id = 0ULL;
            REQUIRE(rr->read_pod(qp_id));
            return qp_id;
        };

        // 8a. Unwritten query with WAIT_BIT fails and poisons session without reaching host driver.
        {
            qiv::gfx::VulkanWireDecoder dec(make_svc());
            uint64_t seq = 1ULL;
            std::optional<qiv::gfx::VkWireReader> rr;
            const uint64_t qp_id = create_ts_qp(dec, seq);
            const uint32_t before_calls = s_get_qp_calls.load(std::memory_order_acquire);
            REQUIRE(w2_dispatch(dec, make_qp_wait_pkt(qp_id, 0u, 1u, seq), rr).vk_result ==
                    VK_ERROR_INITIALIZATION_FAILED);
            REQUIRE(dec.session_poisoned());
            REQUIRE(s_get_qp_calls.load(std::memory_order_acquire) == before_calls);
            dec.destroy_all();
        }

        // 8b. Record & submit WriteTimestamp for query 0 -> WAIT_BIT on query 0 succeeds; ResetQueryPool clears it.
        {
            qiv::gfx::VulkanWireDecoder dec(make_svc());
            uint64_t seq = 1ULL;
            std::optional<qiv::gfx::VkWireReader> rr;
            const auto fx = w2_setup_draw_state_fixture(dec, seq);
            const uint64_t qp_id = create_ts_qp(dec, seq);
            {
                qiv::vk::QivVkCmdRecorder rec;
                REQUIRE(rec.begin(0u, nullptr));
                rec.cmd_reset_query_pool(
                    reinterpret_cast<VkQueryPool>(static_cast<uintptr_t>(qp_id)), 0u, 2u);
                rec.cmd_write_timestamp(
                    VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                    reinterpret_cast<VkQueryPool>(static_cast<uintptr_t>(qp_id)),
                    0u);
                REQUIRE(rec.end());
                REQUIRE(w2_dispatch(dec, rec.build_blob_packet(fx.cb_id, seq++), rr).vk_result == VK_SUCCESS);

                qiv::gfx::VkWireWriter sw;
                REQUIRE(sw.write_pod<uint32_t>(1u));
                REQUIRE(sw.write_pod<uint64_t>(0ULL));
                REQUIRE(sw.write_pod<uint64_t>(0ULL));
                REQUIRE(sw.write_pod<uint64_t>(0ULL));
                const std::array<uint64_t, 1> cbs = {fx.cb_id};
                REQUIRE(sw.write_array<uint64_t>(cbs));
                REQUIRE(sw.write_pod<uint64_t>(0ULL));
                REQUIRE(sw.write_pod<uint8_t>(0u));
                REQUIRE(w2_dispatch(dec, sw.finish_packet(QIV_VK_OP_vkQueueSubmit, seq++), rr).vk_result == VK_SUCCESS);
            }
            const uint32_t before_calls = s_get_qp_calls.load(std::memory_order_acquire);
            REQUIRE(w2_dispatch(dec, make_qp_wait_pkt(qp_id, 0u, 1u, seq), rr).vk_result == VK_SUCCESS);
            REQUIRE(s_get_qp_calls.load(std::memory_order_acquire) == before_calls + 1u);

            // Host ResetQueryPool clears written state -> WAIT_BIT on query 0 rejected again.
            {
                qiv::gfx::VkWireWriter rw;
                REQUIRE(rw.write_pod<uint64_t>(qp_id));
                REQUIRE(rw.write_pod<uint32_t>(0u));
                REQUIRE(rw.write_pod<uint32_t>(1u));
                REQUIRE(w2_dispatch(dec, rw.finish_packet(QIV_VK_OP_vkResetQueryPool, seq++), rr).vk_result ==
                        VK_SUCCESS);
            }
            REQUIRE(w2_dispatch(dec, make_qp_wait_pkt(qp_id, 0u, 1u, seq), rr).vk_result ==
                    VK_ERROR_INITIALIZATION_FAILED);
            REQUIRE(dec.session_poisoned());
            REQUIRE(s_get_qp_calls.load(std::memory_order_acquire) == before_calls + 1u);
            dec.destroy_all();
        }

        // 8c. Unclosed vkCmdBeginQuery rejected at vkEndCommandBuffer.
        {
            qiv::gfx::VulkanWireDecoder dec(make_svc());
            uint64_t seq = 1ULL;
            std::optional<qiv::gfx::VkWireReader> rr;
            const auto fx = w2_setup_draw_state_fixture(dec, seq);
            uint64_t occ_qp = 0ULL;
            {
                qiv::gfx::VkWireWriter w;
                REQUIRE(w.write_pod<uint32_t>(0u));
                REQUIRE(w.write_pod<uint32_t>(VK_QUERY_TYPE_OCCLUSION));
                REQUIRE(w.write_pod<uint32_t>(1u));
                REQUIRE(w.write_pod<uint32_t>(0u));
                REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateQueryPool, seq++), rr).vk_result ==
                        VK_SUCCESS);
                REQUIRE(rr->read_pod(occ_qp));
            }
            qiv::vk::QivVkCmdRecorder rec;
            REQUIRE(rec.begin(0u, nullptr));
            rec.cmd_begin_query(reinterpret_cast<VkQueryPool>(static_cast<uintptr_t>(occ_qp)), 0u, 0u);
            REQUIRE(rec.end());
            REQUIRE(w2_dispatch(dec, rec.build_blob_packet(fx.cb_id, seq++), rr).vk_result ==
                    VK_ERROR_INITIALIZATION_FAILED);
            REQUIRE(dec.session_poisoned());
            dec.destroy_all();
        }
    }

    // 9. Excessive indirect draw/dispatch counts in host-visible memory rejected at vkQueueSubmit (Finding #50).
    {
        qiv::gfx::VulkanWireDecoder dec(make_svc());
        uint64_t seq = 1ULL;
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto fx = w2_setup_draw_state_fixture(dec, seq);

        uint64_t ind_buf = 0ULL;
        uint64_t ind_mem = 0ULL;
        {
            qiv::gfx::VkWireWriter bw;
            REQUIRE(bw.write_pod<uint32_t>(0u));
            REQUIRE(bw.write_pod<uint32_t>(VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT));
            REQUIRE(bw.write_pod<uint64_t>(256ULL));
            REQUIRE(bw.write_pod<uint32_t>(VK_SHARING_MODE_EXCLUSIVE));
            REQUIRE(bw.write_pod<uint32_t>(0u));
            REQUIRE(w2_dispatch(dec, bw.finish_packet(QIV_VK_OP_vkCreateBuffer, seq++), rr).vk_result == VK_SUCCESS);
            REQUIRE(rr->read_pod(ind_buf));

            qiv::gfx::VkWireWriter mw;
            REQUIRE(mw.write_pod<uint64_t>(4096ULL));
            REQUIRE(mw.write_pod<uint32_t>(1u)); // host-visible
            REQUIRE(mw.write_pod<uint32_t>(0u));
            REQUIRE(mw.write_pod<uint64_t>(0ULL));
            REQUIRE(w2_dispatch(dec, mw.finish_packet(QIV_VK_OP_vkAllocateMemory, seq++), rr).vk_result == VK_SUCCESS);
            REQUIRE(rr->read_pod(ind_mem));

            qiv::gfx::VkWireWriter bmw;
            REQUIRE(bmw.write_pod<uint64_t>(ind_buf));
            REQUIRE(bmw.write_pod<uint64_t>(ind_mem));
            REQUIRE(bmw.write_pod<uint64_t>(0ULL));
            REQUIRE(w2_dispatch(dec, bmw.finish_packet(QIV_VK_OP_vkBindBufferMemory, seq++), rr).vk_result ==
                    VK_SUCCESS);
        }

        auto upload_draw = [&](VkDrawIndirectCommand cmd) {
            qiv::gfx::VkWireWriter uw;
            REQUIRE(uw.write_pod<uint64_t>(ind_mem));
            REQUIRE(uw.write_pod<uint64_t>(0ULL));
            REQUIRE(uw.write_bytes(reinterpret_cast<const uint8_t*>(&cmd), sizeof(cmd)));
            REQUIRE(w2_dispatch(dec, uw.finish_packet(QIV_VK_OP_QIV_MEMORY_UPLOAD, seq++), rr).vk_result ==
                    VK_SUCCESS);
        };

        // Record draw indirect from ind_buf.
        {
            qiv::vk::QivVkCmdRecorder rec;
            REQUIRE(rec.begin(0u, nullptr));
            VkRenderPassBeginInfo bi{};
            bi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
            bi.renderPass = reinterpret_cast<VkRenderPass>(static_cast<uintptr_t>(fx.rp_id));
            bi.framebuffer = reinterpret_cast<VkFramebuffer>(static_cast<uintptr_t>(fx.fb_id));
            bi.renderArea = {{0, 0}, {64u, 64u}};
            rec.cmd_begin_render_pass(&bi, VK_SUBPASS_CONTENTS_INLINE);
            rec.cmd_bind_pipeline(VK_PIPELINE_BIND_POINT_GRAPHICS, reinterpret_cast<VkPipeline>(fx.gpipe_novb_id));
            rec.cmd_draw_indirect(reinterpret_cast<VkBuffer>(static_cast<uintptr_t>(ind_buf)), 0ULL, 1u, 16u);
            rec.cmd_end_render_pass();
            REQUIRE(rec.end());
            REQUIRE(w2_dispatch(dec, rec.build_blob_packet(fx.cb_id, seq++), rr).vk_result == VK_SUCCESS);
        }

        auto try_submit = [&]() {
            qiv::gfx::VkWireWriter sw;
            REQUIRE(sw.write_pod<uint32_t>(1u));
            REQUIRE(sw.write_pod<uint64_t>(0ULL));
            REQUIRE(sw.write_pod<uint64_t>(0ULL));
            REQUIRE(sw.write_pod<uint64_t>(0ULL));
            const std::array<uint64_t, 1> cbs = {fx.cb_id};
            REQUIRE(sw.write_array<uint64_t>(cbs));
            REQUIRE(sw.write_pod<uint64_t>(0ULL));
            REQUIRE(sw.write_pod<uint8_t>(0u));
            return w2_dispatch(dec, sw.finish_packet(QIV_VK_OP_vkQueueSubmit, seq++), rr).vk_result;
        };

        // Valid indirect draw passes and reaches host queue.
        upload_draw(VkDrawIndirectCommand{3u, 1u, 0u, 0u});
        const uint32_t submits_before = state.queue_submit_calls.load(std::memory_order_acquire);
        REQUIRE(try_submit() == VK_SUCCESS);
        REQUIRE(state.queue_submit_calls.load(std::memory_order_acquire) == submits_before + 1u);

        // Mutated 18-quintillion-vertex draw rejected at vkQueueSubmit without reaching host queue.
        upload_draw(VkDrawIndirectCommand{0xFF000003u, 0xFEFFFFFFu, 0x00FFFFFFu, 0u});
        REQUIRE(try_submit() == VK_ERROR_INITIALIZATION_FAILED);
        REQUIRE(dec.session_poisoned());
        REQUIRE(state.queue_submit_calls.load(std::memory_order_acquire) == submits_before + 1u);

        dec.destroy_all();
    }

    REQUIRE(live_handles.load(std::memory_order_acquire) == 0u);
    REQUIRE(reg->global_handles.load(std::memory_order_acquire) == 0u);
}

TEST_CASE("S6.1 dEQP-VK.api.smoke.triangle: decoder ignores pTessellationState when pipeline has no tessellation stages",
          "[vulkan][hardening][phase7a5][s61]") {
    static std::atomic<uint32_t> live_handles{0u};
    static std::atomic<uint32_t> create_pipe_calls{0u};
    static std::atomic<bool> saw_non_null_tess{false};
    static std::atomic<bool> saw_non_null_rast_ignored{false};
    live_handles.store(0u, std::memory_order_release);
    create_pipe_calls.store(0u, std::memory_order_release);
    saw_non_null_tess.store(false, std::memory_order_release);
    saw_non_null_rast_ignored.store(false, std::memory_order_release);

    qiv::gfx::QivVkDispatchTable mock_vk{};
    mock_vk.vkCreateShaderModule = +[](VkDevice, const VkShaderModuleCreateInfo*, const VkAllocationCallbacks*,
                                       VkShaderModule* out) -> VkResult {
        static std::atomic<uint64_t> s{0x77100ULL};
        live_handles.fetch_add(1u, std::memory_order_acq_rel);
        *out = reinterpret_cast<VkShaderModule>(static_cast<uintptr_t>(s.fetch_add(1u, std::memory_order_acq_rel)));
        return VK_SUCCESS;
    };
    mock_vk.vkDestroyShaderModule = +[](VkDevice, VkShaderModule, const VkAllocationCallbacks*) {
        live_handles.fetch_sub(1u, std::memory_order_acq_rel);
    };
    mock_vk.vkCreateRenderPass = +[](VkDevice, const VkRenderPassCreateInfo*, const VkAllocationCallbacks*,
                                     VkRenderPass* out) -> VkResult {
        static std::atomic<uint64_t> s{0x77200ULL};
        live_handles.fetch_add(1u, std::memory_order_acq_rel);
        *out = reinterpret_cast<VkRenderPass>(static_cast<uintptr_t>(s.fetch_add(1u, std::memory_order_acq_rel)));
        return VK_SUCCESS;
    };
    mock_vk.vkDestroyRenderPass = +[](VkDevice, VkRenderPass, const VkAllocationCallbacks*) {
        live_handles.fetch_sub(1u, std::memory_order_acq_rel);
    };
    mock_vk.vkCreatePipelineLayout = +[](VkDevice, const VkPipelineLayoutCreateInfo*, const VkAllocationCallbacks*,
                                         VkPipelineLayout* out) -> VkResult {
        static std::atomic<uint64_t> s{0x77300ULL};
        live_handles.fetch_add(1u, std::memory_order_acq_rel);
        *out = reinterpret_cast<VkPipelineLayout>(static_cast<uintptr_t>(s.fetch_add(1u, std::memory_order_acq_rel)));
        return VK_SUCCESS;
    };
    mock_vk.vkDestroyPipelineLayout = +[](VkDevice, VkPipelineLayout, const VkAllocationCallbacks*) {
        live_handles.fetch_sub(1u, std::memory_order_acq_rel);
    };
    mock_vk.vkCreateGraphicsPipelines = +[](VkDevice, VkPipelineCache, uint32_t count,
                                            const VkGraphicsPipelineCreateInfo* cis,
                                            const VkAllocationCallbacks*, VkPipeline* out) -> VkResult {
        static std::atomic<uint64_t> s{0x77400ULL};
        for (uint32_t i = 0u; i < count; ++i) {
            create_pipe_calls.fetch_add(1u, std::memory_order_acq_rel);
            if (cis[i].pTessellationState != nullptr) {
                saw_non_null_tess.store(true, std::memory_order_release);
            }
            if (cis[i].pRasterizationState != nullptr &&
                cis[i].pRasterizationState->rasterizerDiscardEnable == VK_TRUE &&
                (cis[i].pViewportState != nullptr || cis[i].pMultisampleState != nullptr ||
                 cis[i].pDepthStencilState != nullptr || cis[i].pColorBlendState != nullptr)) {
                saw_non_null_rast_ignored.store(true, std::memory_order_release);
            }
            live_handles.fetch_add(1u, std::memory_order_acq_rel);
            out[i] = reinterpret_cast<VkPipeline>(static_cast<uintptr_t>(s.fetch_add(1u, std::memory_order_acq_rel)));
        }
        return VK_SUCCESS;
    };
    mock_vk.vkDestroyPipeline = +[](VkDevice, VkPipeline, const VkAllocationCallbacks*) {
        live_handles.fetch_sub(1u, std::memory_order_acq_rel);
    };

    auto reg = std::make_shared<qiv::gfx::VulkanSessionRegistry>();
    auto make_svc = [&]() {
        qiv::gfx::VulkanHostServices svc{};
        svc.vk = &mock_vk;
        svc.device = reinterpret_cast<VkDevice>(static_cast<uintptr_t>(0xD00DULL));
        svc.host_caps.api_version = VK_API_VERSION_1_2;
        svc.has_device_limits = true;
        svc.device_limits.maxVertexInputBindings = 16u;
        svc.device_limits.maxVertexInputAttributes = 16u;
        svc.device_limits.maxVertexInputBindings = 16u;
        svc.device_limits.maxVertexInputAttributeOffset = 2047u;
        svc.device_limits.maxVertexInputBindingStride = 2048u;
        svc.device_limits.maxVertexOutputComponents = 64u;
        svc.device_limits.maxFragmentInputComponents = 64u;
        svc.device_limits.maxViewports = 16u;
        svc.device_limits.maxViewportDimensions[0] = 4096u;
        svc.device_limits.maxViewportDimensions[1] = 4096u;
        svc.device_limits.viewportBoundsRange[0] = -8192.0f;
        svc.device_limits.viewportBoundsRange[1] = 8191.0f;
        svc.device_limits.maxColorAttachments = 8u;
        svc.device_limits.maxTessellationPatchSize = 32u;
        svc.session_registry = reg;
        return svc;
    };

    const std::vector<uint32_t> vs_spv = {
        0x07230203u, 0x00010000u, 0u, 5u, 0u,
        (2u << 16) | 17u, 1u,
        (3u << 16) | 14u, 0u, 1u,
        (5u << 16) | 15u, 0u, 4u, 0x6E69616Du, 0u,
        (2u << 16) | 19u, 1u,
        (3u << 16) | 33u, 2u, 1u,
        (5u << 16) | 54u, 1u, 4u, 0u, 2u,
        (2u << 16) | 248u, 3u,
        (1u << 16) | 253u,
        (1u << 16) | 56u,
    };
    const std::vector<uint32_t> fs_spv = {
        0x07230203u, 0x00010000u, 0u, 5u, 0u,
        (2u << 16) | 17u, 1u,
        (3u << 16) | 14u, 0u, 1u,
        (5u << 16) | 15u, 4u, 4u, 0x6E69616Du, 0u,
        (3u << 16) | 16u, 4u, 7u,
        (2u << 16) | 19u, 1u,
        (3u << 16) | 33u, 2u, 1u,
        (5u << 16) | 54u, 1u, 4u, 0u, 2u,
        (2u << 16) | 248u, 3u,
        (1u << 16) | 253u,
        (1u << 16) | 56u,
    };

    auto run_case = [&](bool include_fs, bool rast_discard, uint32_t tess_patch_cp) {
        qiv::gfx::VulkanWireDecoder dec(make_svc());
        uint64_t seq = 1ULL;
        std::optional<qiv::gfx::VkWireReader> rr;

        uint64_t rp_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_array<qiv::gfx::vk_wire::WireAttachmentDescription>(nullptr, 0u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(VK_PIPELINE_BIND_POINT_GRAPHICS));
            REQUIRE(w.write_array<qiv::gfx::vk_wire::WireAttachmentRef>(nullptr, 0u));
            REQUIRE(w.write_array<qiv::gfx::vk_wire::WireAttachmentRef>(nullptr, 0u));
            REQUIRE(w.write_array<qiv::gfx::vk_wire::WireAttachmentRef>(nullptr, 0u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod(qiv::gfx::vk_wire::WireAttachmentRef{VK_ATTACHMENT_UNUSED, 0u}));
            REQUIRE(w.write_array<uint32_t>(nullptr, 0u));
            REQUIRE(w.write_array<qiv::gfx::vk_wire::WireSubpassDependency>(nullptr, 0u));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateRenderPass, seq++), rr).vk_result == VK_SUCCESS);
            REQUIRE(rr->read_pod(rp_id));
        }
        uint64_t pl_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_array<uint64_t>(nullptr, 0u));
            REQUIRE(w.write_array<qiv::gfx::vk_wire::WirePushConstantRange>(nullptr, 0u));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreatePipelineLayout, seq++), rr).vk_result ==
                    VK_SUCCESS);
            REQUIRE(rr->read_pod(pl_id));
        }
        const uint64_t vs = w2_create_shader_mod(dec, seq, vs_spv);
        const uint64_t fs = include_fs ? w2_create_shader_mod(dec, seq, fs_spv) : 0ULL;

        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        REQUIRE(w.write_pod<uint32_t>(1u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(include_fs ? 2u : 1u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(VK_SHADER_STAGE_VERTEX_BIT));
        REQUIRE(w.write_pod<uint64_t>(vs));
        REQUIRE(w.write_string("main"));
        REQUIRE(w.write_pod<uint32_t>(0u));
        if (include_fs) {
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(VK_SHADER_STAGE_FRAGMENT_BIT));
            REQUIRE(w.write_pod<uint64_t>(fs));
            REQUIRE(w.write_string("main"));
            REQUIRE(w.write_pod<uint32_t>(0u));
        }
        REQUIRE(w.write_pod<uint8_t>(1u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_array<qiv::gfx::vk_wire::WireVertexInputBinding>(nullptr, 0u));
        REQUIRE(w.write_array<qiv::gfx::vk_wire::WireVertexInputAttribute>(nullptr, 0u));
        REQUIRE(w.write_pod<uint8_t>(1u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint8_t>(1u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(tess_patch_cp));
        REQUIRE(w.write_pod<uint8_t>(1u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(1u));
        qiv::gfx::vk_wire::WireViewport vp{0.0f, 0.0f, 256.0f, 256.0f, 0.0f, 1.0f};
        REQUIRE(w.write_array(&vp, 1u));
        REQUIRE(w.write_pod<uint32_t>(1u));
        qiv::gfx::vk_wire::WireRect2D sc{0, 0, 256u, 256u};
        REQUIRE(w.write_array(&sc, 1u));
        REQUIRE(w.write_pod<uint8_t>(1u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(rast_discard ? 1u : 0u));
        REQUIRE(w.write_pod<uint32_t>(VK_POLYGON_MODE_FILL));
        REQUIRE(w.write_pod<uint32_t>(VK_CULL_MODE_NONE));
        REQUIRE(w.write_pod<uint32_t>(VK_FRONT_FACE_COUNTER_CLOCKWISE));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<float>(0.0f));
        REQUIRE(w.write_pod<float>(0.0f));
        REQUIRE(w.write_pod<float>(0.0f));
        REQUIRE(w.write_pod<float>(1.0f));
        REQUIRE(w.write_pod<uint8_t>(1u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(VK_SAMPLE_COUNT_1_BIT));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<float>(0.0f));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_array<uint32_t>(nullptr, 0u));
        REQUIRE(w.write_pod<uint8_t>(1u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(VK_COMPARE_OP_LESS_OR_EQUAL));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        qiv::gfx::vk_wire::WireStencilOpState sop{};
        REQUIRE(w.write_pod(sop));
        REQUIRE(w.write_pod(sop));
        REQUIRE(w.write_pod<float>(0.0f));
        REQUIRE(w.write_pod<float>(1.0f));
        REQUIRE(w.write_pod<uint8_t>(1u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(VK_LOGIC_OP_CLEAR));
        REQUIRE(w.write_array<qiv::gfx::vk_wire::WireColorBlendAttachment>(nullptr, 0u));
        for (int c = 0; c < 4; ++c) {
            REQUIRE(w.write_pod<float>(0.0f));
        }
        REQUIRE(w.write_pod<uint8_t>(0u));
        REQUIRE(w.write_pod<uint64_t>(pl_id));
        REQUIRE(w.write_pod<uint64_t>(rp_id));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        REQUIRE(w.write_pod<int32_t>(-1));
        REQUIRE(w.write_pod<uint8_t>(0u));

        const auto res = w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateGraphicsPipelines, seq++), rr).vk_result;
        const bool poisoned = dec.session_poisoned();
        dec.destroy_all();
        return std::pair{res, poisoned};
    };

    const auto [res1, poisoned1] = run_case(/*include_fs=*/true, /*rast_discard=*/false, /*tess_patch_cp=*/0u);
    REQUIRE(res1 == VK_SUCCESS);
    REQUIRE(!poisoned1);
    REQUIRE(!saw_non_null_tess.load(std::memory_order_acquire));

    const auto [res2, poisoned2] = run_case(/*include_fs=*/false, /*rast_discard=*/true, /*tess_patch_cp=*/0u);
    REQUIRE(res2 == VK_SUCCESS);
    REQUIRE(!poisoned2);
    REQUIRE(!saw_non_null_rast_ignored.load(std::memory_order_acquire));

    REQUIRE(create_pipe_calls.load(std::memory_order_acquire) == 2u);
    REQUIRE(live_handles.load(std::memory_order_acquire) == 0u);
    REQUIRE(reg->global_handles.load(std::memory_order_acquire) == 0u);
}

TEST_CASE("S6.2 barrier validation allows generic MEMORY_READ/WRITE on TOP/BOTTOM_OF_PIPE while still rejecting invalid stage/access pairs",
          "[gfx][vulkan][s62]") {
    W2MockState state{};
    g_w2_mock = &state;
    auto mock_vk = make_w2_mock_dispatch();
    static std::atomic<uint32_t> s_barrier_calls{0u};
    static std::atomic<uint32_t> s_barrier2_calls{0u};
    s_barrier_calls.store(0u, std::memory_order_release);
    s_barrier2_calls.store(0u, std::memory_order_release);
    mock_vk.vkCmdPipelineBarrier =
        [](VkCommandBuffer, VkPipelineStageFlags, VkPipelineStageFlags, VkDependencyFlags,
           uint32_t, const VkMemoryBarrier*, uint32_t, const VkBufferMemoryBarrier*,
           uint32_t, const VkImageMemoryBarrier*) {
            s_barrier_calls.fetch_add(1u, std::memory_order_acq_rel);
        };
    mock_vk.vkCmdPipelineBarrier2 = [](VkCommandBuffer, const VkDependencyInfo*) {
        s_barrier2_calls.fetch_add(1u, std::memory_order_acq_rel);
    };

    auto reg = std::make_shared<qiv::gfx::VulkanSessionRegistry>();
    std::atomic<uint32_t> live_handles{0u};
    auto make_svc = [&]() {
        qiv::gfx::VulkanHostServices svc{};
        svc.physical_device = reinterpret_cast<VkPhysicalDevice>(static_cast<uintptr_t>(0x6200u));
        svc.device = reinterpret_cast<VkDevice>(static_cast<uintptr_t>(0x6201u));
        svc.queue = reinterpret_cast<VkQueue>(static_cast<uintptr_t>(0x6202u));
        svc.vk = &mock_vk;
        svc.device_local_type_index = 0u;
        svc.host_coherent_type_index = 1u;
        svc.device_local_type_mask = 1u;
        svc.host_coherent_type_mask = 2u;
        svc.memory_properties.memoryTypeCount = 2u;
        svc.memory_properties.memoryTypes[0].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
        svc.memory_properties.memoryTypes[1].propertyFlags =
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        svc.live_vk_handles = &live_handles;
        svc.session_registry = reg;
        svc.host_caps.api_version = VK_API_VERSION_1_2;
        svc.host_caps.max_vertex_input_bindings = 16u;
        svc.has_device_limits = true;
        svc.device_limits.maxVertexInputBindings = 32u;
        svc.device_limits.maxVertexInputAttributes = 32u;
        svc.device_limits.maxVertexInputBindingStride = 2048u;
        svc.device_limits.maxVertexInputAttributeOffset = 2047u;
        svc.device_limits.maxVertexOutputComponents = 64u;
        svc.device_limits.maxFragmentInputComponents = 64u;
        svc.device_limits.maxFragmentOutputAttachments = 8u;
        svc.device_limits.maxColorAttachments = 8u;
        svc.device_limits.maxFramebufferWidth = 4096u;
        svc.device_limits.maxFramebufferHeight = 4096u;
        svc.device_limits.maxFramebufferLayers = 64u;
        svc.device_limits.maxViewports = 1u;
        svc.device_limits.maxViewportDimensions[0] = 4096u;
        svc.device_limits.maxViewportDimensions[1] = 4096u;
        svc.device_limits.viewportBoundsRange[0] = -8192.0f;
        svc.device_limits.viewportBoundsRange[1] = 8191.0f;
        svc.device_limits.maxComputeWorkGroupCount[0] = 65535u;
        svc.device_limits.maxComputeWorkGroupCount[1] = 65535u;
        svc.device_limits.maxComputeWorkGroupCount[2] = 65535u;
        svc.device_limits.maxComputeWorkGroupSize[0] = 1024u;
        svc.device_limits.maxComputeWorkGroupSize[1] = 1024u;
        svc.device_limits.maxComputeWorkGroupSize[2] = 64u;
        svc.device_limits.maxComputeWorkGroupInvocations = 1024u;
        return svc;
    };

    // 1. Valid Godot-style v1 barrier: TOP_OF_PIPE + MEMORY_WRITE -> TRANSFER | BOTTOM_OF_PIPE + TRANSFER_WRITE,
    //    followed by BOTTOM_OF_PIPE + MEMORY_READ -> TOP_OF_PIPE + MEMORY_WRITE, plus v2 TOP_OF_PIPE + MEMORY_WRITE.
    {
        qiv::gfx::VulkanWireDecoder dec(make_svc());
        uint64_t seq = 1ULL;
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto fx = w2_setup_draw_state_fixture(dec, seq);
        const uint64_t img_id = w2_create_bound_image(dec, seq);
        const VkImage img_h = reinterpret_cast<VkImage>(static_cast<uintptr_t>(img_id));

        qiv::vk::QivVkCmdRecorder rec;
        REQUIRE(rec.begin(VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr));
        VkImageMemoryBarrier b1{};
        b1.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b1.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
        b1.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b1.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        b1.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        b1.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b1.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b1.image = img_h;
        b1.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
        rec.cmd_pipeline_barrier(
            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
            0u, 0u, nullptr, 0u, nullptr, 1u, &b1);

        VkImageMemoryBarrier b2 = b1;
        b2.srcAccessMask = VK_ACCESS_MEMORY_READ_BIT;
        b2.dstAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
        b2.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        b2.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        rec.cmd_pipeline_barrier(
            VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
            0u, 0u, nullptr, 0u, nullptr, 1u, &b2);

        VkImageMemoryBarrier2 b2_v2{};
        b2_v2.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        b2_v2.srcStageMask = VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT;
        b2_v2.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
        b2_v2.dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
        b2_v2.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        b2_v2.oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        b2_v2.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        b2_v2.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b2_v2.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b2_v2.image = img_h;
        b2_v2.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
        VkDependencyInfo dep{};
        dep.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        dep.imageMemoryBarrierCount = 1u;
        dep.pImageMemoryBarriers = &b2_v2;
        rec.cmd_pipeline_barrier2(&dep);

        REQUIRE(rec.end());
        REQUIRE(w2_dispatch(dec, rec.build_blob_packet(fx.cb_id, seq++), rr).vk_result == VK_SUCCESS);
        REQUIRE_FALSE(dec.session_poisoned());
        REQUIRE(s_barrier_calls.load(std::memory_order_acquire) == 2u);
        REQUIRE(s_barrier2_calls.load(std::memory_order_acquire) == 1u);
        dec.destroy_all();
    }

    // 2. Negative control: TOP_OF_PIPE + TRANSFER_WRITE is still invalid (VUID-02819) and poisons session.
    {
        qiv::gfx::VulkanWireDecoder dec(make_svc());
        uint64_t seq = 1ULL;
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto fx = w2_setup_draw_state_fixture(dec, seq);
        const uint64_t img_id = w2_create_bound_image(dec, seq);
        const VkImage img_h = reinterpret_cast<VkImage>(static_cast<uintptr_t>(img_id));

        qiv::vk::QivVkCmdRecorder rec;
        REQUIRE(rec.begin(VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr));
        VkImageMemoryBarrier bad{};
        bad.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        bad.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        bad.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT;
        bad.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        bad.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        bad.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bad.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bad.image = img_h;
        bad.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
        rec.cmd_pipeline_barrier(
            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
            VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
            0u, 0u, nullptr, 0u, nullptr, 1u, &bad);
        REQUIRE(rec.end());
        const uint32_t before = s_barrier_calls.load(std::memory_order_acquire);
        REQUIRE(w2_dispatch(dec, rec.build_blob_packet(fx.cb_id, seq++), rr).vk_result ==
                VK_ERROR_INITIALIZATION_FAILED);
        REQUIRE(dec.session_poisoned());
        REQUIRE(s_barrier_calls.load(std::memory_order_acquire) == before);
        dec.destroy_all();
    }

    REQUIRE(live_handles.load(std::memory_order_acquire) == 0u);
    REQUIRE(reg->global_handles.load(std::memory_order_acquire) == 0u);
}

TEST_CASE("S6.2 Depth-stencil resolve modes and VkImageViewUsageCreateInfo validation",
          "[gfx][vulkan][s62]") {
    W2MockState state{};
    g_w2_mock = &state;
    auto mock_vk = make_w2_mock_dispatch();

    static std::atomic<uint32_t> s_rp2_calls{0u};
    static std::atomic<uint32_t> s_last_depth_rmode{0u};
    static std::atomic<uint32_t> s_last_stencil_rmode{0u};
    static std::atomic<uint32_t> s_iv_usage_override_seen{0u};
    static std::atomic<uint32_t> s_iv_usage_value{0u};
    s_rp2_calls.store(0u, std::memory_order_release);
    s_last_depth_rmode.store(0u, std::memory_order_release);
    s_last_stencil_rmode.store(0u, std::memory_order_release);
    s_iv_usage_override_seen.store(0u, std::memory_order_release);
    s_iv_usage_value.store(0u, std::memory_order_release);

    mock_vk.vkCreateRenderPass2 = [](VkDevice,
                                     const VkRenderPassCreateInfo2* ci,
                                     const VkAllocationCallbacks*,
                                     VkRenderPass* out) -> VkResult {
        s_rp2_calls.fetch_add(1u, std::memory_order_relaxed);
        if (ci != nullptr && ci->subpassCount > 0u && ci->pSubpasses != nullptr) {
            const auto* pnext = reinterpret_cast<const VkBaseInStructure*>(ci->pSubpasses[0].pNext);
            while (pnext != nullptr) {
                if (pnext->sType == VK_STRUCTURE_TYPE_SUBPASS_DESCRIPTION_DEPTH_STENCIL_RESOLVE) {
                    const auto* dsr =
                        reinterpret_cast<const VkSubpassDescriptionDepthStencilResolve*>(pnext);
                    s_last_depth_rmode.store(static_cast<uint32_t>(dsr->depthResolveMode), std::memory_order_release);
                    s_last_stencil_rmode.store(
                        static_cast<uint32_t>(dsr->stencilResolveMode), std::memory_order_release);
                }
                pnext = pnext->pNext;
            }
        }
        *out = reinterpret_cast<VkRenderPass>(static_cast<uintptr_t>(0x9801u));
        return VK_SUCCESS;
    };
    mock_vk.vkCreateImageView = [](VkDevice,
                                   const VkImageViewCreateInfo* ci,
                                   const VkAllocationCallbacks*,
                                   VkImageView* out) -> VkResult {
        if (ci != nullptr) {
            const auto* pnext = reinterpret_cast<const VkBaseInStructure*>(ci->pNext);
            while (pnext != nullptr) {
                if (pnext->sType == VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO) {
                    const auto* uci = reinterpret_cast<const VkImageViewUsageCreateInfo*>(pnext);
                    s_iv_usage_override_seen.fetch_add(1u, std::memory_order_relaxed);
                    s_iv_usage_value.store(static_cast<uint32_t>(uci->usage), std::memory_order_release);
                }
                pnext = pnext->pNext;
            }
        }
        *out = reinterpret_cast<VkImageView>(static_cast<uintptr_t>(0x9802u));
        return VK_SUCCESS;
    };
    mock_vk.vkGetPhysicalDeviceFormatProperties =
        [](VkPhysicalDevice, VkFormat fmt, VkFormatProperties* props) {
            *props = VkFormatProperties{};
            if (fmt == VK_FORMAT_R8G8B8A8_UNORM) {
                props->optimalTilingFeatures =
                    VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
                    VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT |
                    VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT |
                    VK_FORMAT_FEATURE_TRANSFER_SRC_BIT |
                    VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
            } else if (fmt == VK_FORMAT_R8G8B8A8_SRGB) {
                // Real desktop GPUs do NOT support STORAGE_IMAGE on R8G8B8A8_SRGB.
                props->optimalTilingFeatures =
                    VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
                    VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT |
                    VK_FORMAT_FEATURE_TRANSFER_SRC_BIT |
                    VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
            } else if (fmt == VK_FORMAT_D24_UNORM_S8_UINT) {
                props->optimalTilingFeatures = VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT;
            }
        };

    auto reg = std::make_shared<qiv::gfx::VulkanSessionRegistry>();
    std::atomic<uint32_t> live_handles{0u};

    auto make_svc = [&](uint32_t ds_caps_word) {
        qiv::gfx::VulkanHostServices svc{};
        svc.physical_device = reinterpret_cast<VkPhysicalDevice>(static_cast<uintptr_t>(0x5200u));
        svc.device = reinterpret_cast<VkDevice>(static_cast<uintptr_t>(0x5201u));
        svc.queue = reinterpret_cast<VkQueue>(static_cast<uintptr_t>(0x5202u));
        svc.vk = &mock_vk;
        svc.device_local_type_index = 0u;
        svc.host_coherent_type_index = 1u;
        svc.device_local_type_mask = 1u;
        svc.host_coherent_type_mask = 2u;
        svc.memory_properties.memoryTypeCount = 2u;
        svc.memory_properties.memoryTypes[0].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
        svc.memory_properties.memoryTypes[1].propertyFlags =
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        svc.live_vk_handles = &live_handles;
        svc.session_registry = reg;
        svc.host_caps.api_version = VK_API_VERSION_1_2;
        svc.host_caps.vk12_feature_bits = qiv::gfx::kVk12FeatSeparateDepthStencilLayouts;
        svc.host_caps.caps_reserved0 = ds_caps_word;
        svc.has_device_limits = true;
        svc.device_limits.maxColorAttachments = 8u;
        svc.device_limits.maxImageDimension2D = 4096u;
        svc.device_limits.maxImageArrayLayers = 64u;
        return svc;
    };

    // 0. Capability encode/decode round-trip and non-core bit masking.
    {
        uint32_t dm = 0u;
        uint32_t sm = 0u;
        bool inone = true;
        bool indep = true;
        qiv::gfx::decode_ds_resolve_caps(0u, dm, sm, inone, indep);
        REQUIRE(dm == VK_RESOLVE_MODE_SAMPLE_ZERO_BIT);
        REQUIRE(sm == VK_RESOLVE_MODE_SAMPLE_ZERO_BIT);
        REQUIRE_FALSE(inone);
        REQUIRE_FALSE(indep);

        const uint32_t enc = qiv::gfx::encode_ds_resolve_caps(
            VK_RESOLVE_MODE_SAMPLE_ZERO_BIT | VK_RESOLVE_MODE_AVERAGE_BIT |
                VK_RESOLVE_MODE_MIN_BIT | VK_RESOLVE_MODE_MAX_BIT | 0x10u,
            VK_RESOLVE_MODE_SAMPLE_ZERO_BIT | VK_RESOLVE_MODE_AVERAGE_BIT |
                VK_RESOLVE_MODE_MIN_BIT | VK_RESOLVE_MODE_MAX_BIT | 0x10u,
            true,
            true);
        qiv::gfx::decode_ds_resolve_caps(enc, dm, sm, inone, indep);
        REQUIRE(dm == (VK_RESOLVE_MODE_SAMPLE_ZERO_BIT | VK_RESOLVE_MODE_AVERAGE_BIT |
                       VK_RESOLVE_MODE_MIN_BIT | VK_RESOLVE_MODE_MAX_BIT));
        REQUIRE(sm == (VK_RESOLVE_MODE_SAMPLE_ZERO_BIT | VK_RESOLVE_MODE_MIN_BIT |
                       VK_RESOLVE_MODE_MAX_BIT));
        REQUIRE(inone);
        REQUIRE(indep);
    }

    auto send_ds_resolve_rp2 = [&](uint32_t ds_caps_word,
                                   uint32_t dmode,
                                   uint32_t smode) -> VkResult {
        qiv::gfx::VulkanWireDecoder dec(make_svc(ds_caps_word));
        std::optional<qiv::gfx::VkWireReader> rr;
        qiv::gfx::VkWireWriter w;
        const std::array<qiv::gfx::vk_wire::WireAttachmentDescription2, 2> atts = {{
            {0u, VK_FORMAT_D24_UNORM_S8_UINT, VK_SAMPLE_COUNT_4_BIT,
             VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE,
             VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE,
             VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
             VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, 0u, 0u, 0u},
            {0u, VK_FORMAT_D24_UNORM_S8_UINT, VK_SAMPLE_COUNT_1_BIT,
             VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE,
             VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE,
             VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
             VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, 0u, 0u, 0u},
        }};
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_array<qiv::gfx::vk_wire::WireAttachmentDescription2>(atts));
        REQUIRE(w.write_pod<uint32_t>(1u)); // subpassCount
        REQUIRE(w.write_pod<uint32_t>(0u)); // sp_flags
        REQUIRE(w.write_pod<uint32_t>(VK_PIPELINE_BIND_POINT_GRAPHICS));
        REQUIRE(w.write_pod<uint32_t>(0u)); // view_mask
        REQUIRE(w.write_array<qiv::gfx::vk_wire::WireAttachmentRef2>(nullptr, 0u));
        REQUIRE(w.write_array<qiv::gfx::vk_wire::WireAttachmentRef2>(nullptr, 0u));
        REQUIRE(w.write_array<qiv::gfx::vk_wire::WireAttachmentRef2>(nullptr, 0u));
        REQUIRE(w.write_pod<uint32_t>(1u)); // has_ds
        REQUIRE(w.write_pod(qiv::gfx::vk_wire::WireAttachmentRef2{
            0u, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, 0u, 0u, 0u}));
        REQUIRE(w.write_pod<uint32_t>(1u)); // has_ds_resolve
        REQUIRE(w.write_pod<uint32_t>(dmode));
        REQUIRE(w.write_pod<uint32_t>(smode));
        REQUIRE(w.write_pod(qiv::gfx::vk_wire::WireAttachmentRef2{
            1u, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, 0u, 0u, 0u}));
        REQUIRE(w.write_array<uint32_t>(nullptr, 0u));
        REQUIRE(w.write_array<qiv::gfx::vk_wire::WireSubpassDependency2>(nullptr, 0u));
        REQUIRE(w.write_array<uint32_t>(nullptr, 0u));
        const auto rh = w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateRenderPass2, 1ULL), rr);
        dec.destroy_all();
        return static_cast<VkResult>(rh.vk_result);
    };

    const uint32_t full_ds_caps = qiv::gfx::encode_ds_resolve_caps(
        VK_RESOLVE_MODE_SAMPLE_ZERO_BIT | VK_RESOLVE_MODE_AVERAGE_BIT |
            VK_RESOLVE_MODE_MIN_BIT | VK_RESOLVE_MODE_MAX_BIT,
        VK_RESOLVE_MODE_SAMPLE_ZERO_BIT | VK_RESOLVE_MODE_MIN_BIT | VK_RESOLVE_MODE_MAX_BIT,
        true,
        true);

    // 1. Godot 4.8 Forward Mobile MSAA reverse-Z depth resolve: MAX_BIT depth + NONE stencil on D24S8.
    REQUIRE(send_ds_resolve_rp2(full_ds_caps, VK_RESOLVE_MODE_MAX_BIT, VK_RESOLVE_MODE_NONE) == VK_SUCCESS);
    REQUIRE(s_last_depth_rmode.load(std::memory_order_acquire) == VK_RESOLVE_MODE_MAX_BIT);
    REQUIRE(s_last_stencil_rmode.load(std::memory_order_acquire) == VK_RESOLVE_MODE_NONE);

    // 2. Negative controls: disallowed when host caps omit MAX_BIT or independentResolveNone/independentResolve.
    REQUIRE(send_ds_resolve_rp2(0u, VK_RESOLVE_MODE_MAX_BIT, VK_RESOLVE_MODE_NONE) ==
            VK_ERROR_INITIALIZATION_FAILED);
    const uint32_t no_indep_none_caps = qiv::gfx::encode_ds_resolve_caps(
        VK_RESOLVE_MODE_SAMPLE_ZERO_BIT | VK_RESOLVE_MODE_MAX_BIT,
        VK_RESOLVE_MODE_SAMPLE_ZERO_BIT | VK_RESOLVE_MODE_MAX_BIT,
        false,
        true);
    REQUIRE(send_ds_resolve_rp2(no_indep_none_caps, VK_RESOLVE_MODE_MAX_BIT, VK_RESOLVE_MODE_NONE) ==
            VK_ERROR_INITIALIZATION_FAILED);
    const uint32_t no_indep_caps = qiv::gfx::encode_ds_resolve_caps(
        VK_RESOLVE_MODE_SAMPLE_ZERO_BIT | VK_RESOLVE_MODE_MIN_BIT | VK_RESOLVE_MODE_MAX_BIT,
        VK_RESOLVE_MODE_SAMPLE_ZERO_BIT | VK_RESOLVE_MODE_MIN_BIT | VK_RESOLVE_MODE_MAX_BIT,
        true,
        false);
    REQUIRE(send_ds_resolve_rp2(no_indep_caps, VK_RESOLVE_MODE_MAX_BIT, VK_RESOLVE_MODE_MIN_BIT) ==
            VK_ERROR_INITIALIZATION_FAILED);
    REQUIRE(send_ds_resolve_rp2(full_ds_caps, VK_RESOLVE_MODE_MAX_BIT, VK_RESOLVE_MODE_AVERAGE_BIT) ==
            VK_ERROR_INITIALIZATION_FAILED);

    // 3. VkImageViewUsageCreateInfo: R8G8B8A8_UNORM mutable+extended_usage image with STORAGE_BIT
    //    creating an R8G8B8A8_SRGB view restricted to SAMPLED|COLOR_ATTACHMENT (no STORAGE_BIT).
    {
        qiv::gfx::VulkanWireDecoder dec(make_svc(full_ds_caps));
        uint64_t seq = 1ULL;
        std::optional<qiv::gfx::VkWireReader> rr;
        uint64_t img_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(
                VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT));
            REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_TYPE_2D));
            REQUIRE(w.write_pod<uint32_t>(VK_FORMAT_R8G8B8A8_UNORM));
            REQUIRE(w.write_pod<uint32_t>(64u));
            REQUIRE(w.write_pod<uint32_t>(64u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(VK_SAMPLE_COUNT_1_BIT));
            REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_TILING_OPTIMAL));
            REQUIRE(w.write_pod<uint32_t>(
                VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT));
            REQUIRE(w.write_pod<uint32_t>(VK_SHARING_MODE_EXCLUSIVE));
            REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_LAYOUT_UNDEFINED));
            REQUIRE(w.write_pod<uint32_t>(0u)); // qfCount
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateImage, seq++), rr).vk_result == VK_SUCCESS);
            REQUIRE(rr->read_pod(img_id));
        }
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint64_t>(img_id));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkGetImageMemoryRequirements, seq++), rr).vk_result ==
                    VK_SUCCESS);
        }
        uint64_t mem_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint64_t>(8192ULL));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint64_t>(0ULL));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkAllocateMemory, seq++), rr).vk_result == VK_SUCCESS);
            REQUIRE(rr->read_pod(mem_id));
        }
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint64_t>(img_id));
            REQUIRE(w.write_pod<uint64_t>(mem_id));
            REQUIRE(w.write_pod<uint64_t>(0ULL));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkBindImageMemory, seq++), rr).vk_result == VK_SUCCESS);
        }

        // Valid restricted SRGB view omitting STORAGE_BIT.
        const uint32_t srgb_usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint64_t>(img_id));
            REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_VIEW_TYPE_2D));
            REQUIRE(w.write_pod<uint32_t>(VK_FORMAT_R8G8B8A8_SRGB));
            REQUIRE(w.write_pod<uint32_t>(VK_COMPONENT_SWIZZLE_IDENTITY));
            REQUIRE(w.write_pod<uint32_t>(VK_COMPONENT_SWIZZLE_IDENTITY));
            REQUIRE(w.write_pod<uint32_t>(VK_COMPONENT_SWIZZLE_IDENTITY));
            REQUIRE(w.write_pod<uint32_t>(VK_COMPONENT_SWIZZLE_IDENTITY));
            REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_ASPECT_COLOR_BIT));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(srgb_usage));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateImageView, seq++), rr).vk_result ==
                    VK_SUCCESS);
            REQUIRE(s_iv_usage_override_seen.load(std::memory_order_acquire) == 1u);
            REQUIRE(s_iv_usage_value.load(std::memory_order_acquire) == srgb_usage);
        }

        // Invalid: SRGB view WITHOUT usage override inherits STORAGE_BIT -> rejected (VUID-02275).
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint64_t>(img_id));
            REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_VIEW_TYPE_2D));
            REQUIRE(w.write_pod<uint32_t>(VK_FORMAT_R8G8B8A8_SRGB));
            REQUIRE(w.write_pod<uint32_t>(VK_COMPONENT_SWIZZLE_IDENTITY));
            REQUIRE(w.write_pod<uint32_t>(VK_COMPONENT_SWIZZLE_IDENTITY));
            REQUIRE(w.write_pod<uint32_t>(VK_COMPONENT_SWIZZLE_IDENTITY));
            REQUIRE(w.write_pod<uint32_t>(VK_COMPONENT_SWIZZLE_IDENTITY));
            REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_ASPECT_COLOR_BIT));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateImageView, seq++), rr).vk_result ==
                    VK_ERROR_INITIALIZATION_FAILED);
        }

        // Invalid: view_usage superset of parent image usage -> rejected (VUID-01587).
        {
            qiv::gfx::VulkanWireDecoder dec2(make_svc(full_ds_caps));
            uint64_t seq2 = 1ULL;
            const uint64_t img2 = w2_create_bound_image(dec2, seq2);
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint64_t>(img2));
            REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_VIEW_TYPE_2D));
            REQUIRE(w.write_pod<uint32_t>(VK_FORMAT_R8G8B8A8_UNORM));
            REQUIRE(w.write_pod<uint32_t>(VK_COMPONENT_SWIZZLE_IDENTITY));
            REQUIRE(w.write_pod<uint32_t>(VK_COMPONENT_SWIZZLE_IDENTITY));
            REQUIRE(w.write_pod<uint32_t>(VK_COMPONENT_SWIZZLE_IDENTITY));
            REQUIRE(w.write_pod<uint32_t>(VK_COMPONENT_SWIZZLE_IDENTITY));
            REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_ASPECT_COLOR_BIT));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT));
            REQUIRE(w2_dispatch(dec2, w.finish_packet(QIV_VK_OP_vkCreateImageView, seq2++), rr).vk_result ==
                    VK_ERROR_INITIALIZATION_FAILED);
            dec2.destroy_all();
        }
        dec.destroy_all();
    }

    REQUIRE(live_handles.load(std::memory_order_acquire) == 0u);
    REQUIRE(reg->global_handles.load(std::memory_order_acquire) == 0u);
}

TEST_CASE("S6.3 Oracle Findings #57-#64: replay, dynamic state, event stage mask, and PointSize",
          "[vulkan][hardening][s63]") {
    static std::atomic<uint32_t> s_next_subpass_calls{0u};
    static std::atomic<uint32_t> s_end_rp_calls{0u};
    static std::atomic<uint32_t> s_draw_calls{0u};
    static std::atomic<uint32_t> s_barrier_calls{0u};
    static std::atomic<uint32_t> s_dev_mask_calls{0u};
    static std::atomic<uint32_t> s_wait_ev_calls{0u};
    s_next_subpass_calls.store(0u, std::memory_order_relaxed);
    s_end_rp_calls.store(0u, std::memory_order_relaxed);
    s_draw_calls.store(0u, std::memory_order_relaxed);
    s_barrier_calls.store(0u, std::memory_order_relaxed);
    s_dev_mask_calls.store(0u, std::memory_order_relaxed);
    s_wait_ev_calls.store(0u, std::memory_order_relaxed);

    W2MockState state{};
    g_w2_mock = &state;
    auto mock_vk = make_w2_mock_dispatch();
    mock_vk.vkCmdNextSubpass = [](VkCommandBuffer, VkSubpassContents) {
        s_next_subpass_calls.fetch_add(1u, std::memory_order_relaxed);
    };
    mock_vk.vkCmdEndRenderPass = [](VkCommandBuffer) {
        s_end_rp_calls.fetch_add(1u, std::memory_order_relaxed);
    };
    mock_vk.vkCmdBeginRendering = [](VkCommandBuffer, const VkRenderingInfo*) {};
    mock_vk.vkCmdEndRendering = [](VkCommandBuffer) {};
    mock_vk.vkCmdPipelineBarrier = [](VkCommandBuffer, VkPipelineStageFlags, VkPipelineStageFlags,
                                      VkDependencyFlags, uint32_t, const VkMemoryBarrier*, uint32_t,
                                      const VkBufferMemoryBarrier*, uint32_t, const VkImageMemoryBarrier*) {
        s_barrier_calls.fetch_add(1u, std::memory_order_relaxed);
    };
    mock_vk.vkCreateEvent = [](VkDevice, const VkEventCreateInfo*, const VkAllocationCallbacks*, VkEvent* out) {
        *out = reinterpret_cast<VkEvent>(static_cast<uintptr_t>(0x6310u));
        return VK_SUCCESS;
    };
    mock_vk.vkDestroyEvent = [](VkDevice, VkEvent, const VkAllocationCallbacks*) {};
    mock_vk.vkCmdSetEvent = [](VkCommandBuffer, VkEvent, VkPipelineStageFlags) {};
    mock_vk.vkCmdWaitEvents = [](VkCommandBuffer, uint32_t, const VkEvent*, VkPipelineStageFlags,
                                 VkPipelineStageFlags, uint32_t, const VkMemoryBarrier*, uint32_t,
                                 const VkBufferMemoryBarrier*, uint32_t, const VkImageMemoryBarrier*) {
        s_wait_ev_calls.fetch_add(1u, std::memory_order_relaxed);
    };
    mock_vk.vkCmdSetDeviceMask = [](VkCommandBuffer, uint32_t) {
        s_dev_mask_calls.fetch_add(1u, std::memory_order_relaxed);
    };
    mock_vk.vkCmdBindVertexBuffers2 = [](VkCommandBuffer, uint32_t, uint32_t, const VkBuffer*,
                                         const VkDeviceSize*, const VkDeviceSize*, const VkDeviceSize*) {};
    mock_vk.vkCmdSetDepthTestEnable = [](VkCommandBuffer, VkBool32) {};
    mock_vk.vkCmdSetDepthWriteEnable = [](VkCommandBuffer, VkBool32) {};
    mock_vk.vkCmdDraw = [](VkCommandBuffer, uint32_t, uint32_t, uint32_t, uint32_t) {
        s_draw_calls.fetch_add(1u, std::memory_order_relaxed);
    };

    auto reg = std::make_shared<qiv::gfx::VulkanSessionRegistry>();
    std::atomic<uint32_t> live_handles{0u};

    auto make_svc = [&]() {
        qiv::gfx::VulkanHostServices svc{};
        svc.device = reinterpret_cast<VkDevice>(static_cast<uintptr_t>(0x6301u));
        svc.queue = reinterpret_cast<VkQueue>(static_cast<uintptr_t>(0x6302u));
        svc.vk = &mock_vk;
        svc.device_local_type_index = 0u;
        svc.host_coherent_type_index = 1u;
        svc.device_local_type_mask = 1u;
        svc.host_coherent_type_mask = 2u;
        svc.memory_properties.memoryTypeCount = 2u;
        svc.memory_properties.memoryTypes[0].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
        svc.memory_properties.memoryTypes[1].propertyFlags =
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        svc.live_vk_handles = &live_handles;
        svc.session_registry = reg;
        svc.host_caps.api_version = VK_API_VERSION_1_3;
        svc.host_caps.feature_bits = qiv::gfx::kVkFeatFillModeNonSolid;
        svc.dynamic_rendering_enabled = true;
        svc.extended_dynamic_state_enabled = true;
        svc.extended_dynamic_state2_enabled = true;
        svc.has_device_limits = true;
        svc.device_limits.maxViewports = 16u;
        svc.device_limits.maxViewportDimensions[0] = 4096u;
        svc.device_limits.maxViewportDimensions[1] = 4096u;
        svc.device_limits.viewportBoundsRange[0] = -8192.0f;
        svc.device_limits.viewportBoundsRange[1] = 8192.0f;
        svc.device_limits.maxColorAttachments = 8u;
        svc.device_limits.maxFramebufferLayers = 64u;
        svc.device_limits.maxViewports = 16u;
        svc.device_limits.maxViewportDimensions[0] = 4096u;
        svc.device_limits.maxViewportDimensions[1] = 4096u;
        svc.device_limits.viewportBoundsRange[0] = -8192.0f;
        svc.device_limits.viewportBoundsRange[1] = 8192.0f;
        svc.device_limits.maxVertexInputBindings = 16u;
        svc.device_limits.maxVertexInputAttributes = 16u;
        svc.device_limits.maxVertexInputAttributeOffset = 2048u;
        svc.device_limits.maxVertexInputBindingStride = 2048u;
        svc.device_limits.maxVertexInputBindings = 16u;
        svc.device_limits.maxVertexInputAttributes = 16u;
        svc.device_limits.maxVertexInputAttributeOffset = 2048u;
        svc.device_limits.maxVertexInputBindingStride = 2048u;
        svc.device_limits.maxComputeWorkGroupSize[0] = 128u;
        svc.device_limits.maxComputeWorkGroupSize[1] = 128u;
        svc.device_limits.maxComputeWorkGroupSize[2] = 64u;
        svc.device_limits.maxComputeWorkGroupInvocations = 128u;
        svc.device_limits.framebufferColorSampleCounts = VK_SAMPLE_COUNT_1_BIT;
        svc.device_limits.framebufferDepthSampleCounts = VK_SAMPLE_COUNT_1_BIT;
        svc.device_limits.framebufferStencilSampleCounts = VK_SAMPLE_COUNT_1_BIT;
        return svc;
    };

    auto create_custom_gfx_pipe = [&](qiv::gfx::VulkanWireDecoder& dec,
                                      uint64_t& seq,
                                      uint64_t vs_id,
                                      uint64_t fs_id,
                                      uint64_t pl_id,
                                      uint64_t rp_id,
                                      uint32_t topology,
                                      uint32_t poly_mode,
                                      const std::vector<qiv::gfx::vk_wire::WireVertexInputBinding>& vbs,
                                      const std::vector<qiv::gfx::vk_wire::WireVertexInputAttribute>& vas,
                                      const std::vector<uint32_t>& dyn_states,
                                      uint64_t* out_id) -> VkResult {
        std::optional<qiv::gfx::VkWireReader> rr;
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        REQUIRE(w.write_pod<uint32_t>(1u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(2u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(VK_SHADER_STAGE_VERTEX_BIT));
        REQUIRE(w.write_pod<uint64_t>(vs_id));
        REQUIRE(w.write_string("main"));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(VK_SHADER_STAGE_FRAGMENT_BIT));
        REQUIRE(w.write_pod<uint64_t>(fs_id));
        REQUIRE(w.write_string("main"));
        REQUIRE(w.write_pod<uint32_t>(0u));
        // VertexInput
        REQUIRE(w.write_pod<uint8_t>(1u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_array<qiv::gfx::vk_wire::WireVertexInputBinding>(vbs));
        REQUIRE(w.write_array<qiv::gfx::vk_wire::WireVertexInputAttribute>(vas));
        // InputAssembly
        REQUIRE(w.write_pod<uint8_t>(1u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(topology));
        REQUIRE(w.write_pod<uint32_t>(0u));
        // Tessellation
        REQUIRE(w.write_pod<uint8_t>(0u));
        // Viewport
        REQUIRE(w.write_pod<uint8_t>(1u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(1u));
        const qiv::gfx::vk_wire::WireViewport vp{0.0f, 0.0f, 64.0f, 64.0f, 0.0f, 1.0f};
        REQUIRE(w.write_array(&vp, 1u));
        REQUIRE(w.write_pod<uint32_t>(1u));
        const qiv::gfx::vk_wire::WireRect2D sc{0, 0, 64u, 64u};
        REQUIRE(w.write_array(&sc, 1u));
        // Rasterization
        REQUIRE(w.write_pod<uint8_t>(1u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(poly_mode));
        REQUIRE(w.write_pod<uint32_t>(VK_CULL_MODE_NONE));
        REQUIRE(w.write_pod<uint32_t>(VK_FRONT_FACE_COUNTER_CLOCKWISE));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<float>(0.0f));
        REQUIRE(w.write_pod<float>(0.0f));
        REQUIRE(w.write_pod<float>(0.0f));
        REQUIRE(w.write_pod<float>(1.0f));
        // Multisample
        REQUIRE(w.write_pod<uint8_t>(1u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(VK_SAMPLE_COUNT_1_BIT));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<float>(0.0f));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_array<uint32_t>(nullptr, 0u));
        // DepthStencil & ColorBlend
        REQUIRE(w.write_pod<uint8_t>(0u));
        REQUIRE(w.write_pod<uint8_t>(0u));
        // DynamicState
        if (!dyn_states.empty()) {
            REQUIRE(w.write_pod<uint8_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_array<uint32_t>(dyn_states));
        } else {
            REQUIRE(w.write_pod<uint8_t>(0u));
        }
        // Layout / RP / Base / DynRen
        REQUIRE(w.write_pod<uint64_t>(pl_id));
        REQUIRE(w.write_pod<uint64_t>(rp_id));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        REQUIRE(w.write_pod<int32_t>(-1));
        REQUIRE(w.write_pod<uint8_t>(0u));
        const auto rep = w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateGraphicsPipelines, seq++), rr);
        if (rep.vk_result == VK_SUCCESS && out_id != nullptr) {
            const auto ids = rr->read_array<uint64_t>(4u);
            REQUIRE(ids.has_value());
            *out_id = (*ids)[0];
        }
        return static_cast<VkResult>(rep.vk_result);
    };

    // #57: aborting inside subpass 0 of a 2-subpass RP on a non-resettable pool must step NextSubpass before EndRP.
    {
        qiv::gfx::VulkanWireDecoder dec(make_svc());
        uint64_t seq = 1ULL;
        std::optional<qiv::gfx::VkWireReader> rr;
        uint64_t rp2_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_array<qiv::gfx::vk_wire::WireAttachmentDescription>(nullptr, 0u));
            REQUIRE(w.write_pod<uint32_t>(2u)); // 2 subpasses
            for (int sp = 0; sp < 2; ++sp) {
                REQUIRE(w.write_pod<uint32_t>(0u));
                REQUIRE(w.write_pod<uint32_t>(VK_PIPELINE_BIND_POINT_GRAPHICS));
                REQUIRE(w.write_array<qiv::gfx::vk_wire::WireAttachmentRef>(nullptr, 0u));
                REQUIRE(w.write_array<qiv::gfx::vk_wire::WireAttachmentRef>(nullptr, 0u));
                REQUIRE(w.write_array<qiv::gfx::vk_wire::WireAttachmentRef>(nullptr, 0u));
                REQUIRE(w.write_pod<uint32_t>(0u));
                REQUIRE(w.write_pod(qiv::gfx::vk_wire::WireAttachmentRef{VK_ATTACHMENT_UNUSED, 0u}));
                REQUIRE(w.write_array<uint32_t>(nullptr, 0u));
            }
            REQUIRE(w.write_array<qiv::gfx::vk_wire::WireSubpassDependency>(nullptr, 0u));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateRenderPass, seq++), rr).vk_result == VK_SUCCESS);
            REQUIRE(rr->read_pod(rp2_id));
        }
        uint64_t fb2_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint64_t>(rp2_id));
            REQUIRE(w.write_pod<uint32_t>(64u));
            REQUIRE(w.write_pod<uint32_t>(64u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_array<uint64_t>(nullptr, 0u));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateFramebuffer, seq++), rr).vk_result == VK_SUCCESS);
            REQUIRE(rr->read_pod(fb2_id));
        }
        uint64_t nr_cp = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u)); // non-resettable command pool
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateCommandPool, seq++), rr).vk_result == VK_SUCCESS);
            REQUIRE(rr->read_pod(nr_cp));
        }
        uint64_t nr_cb = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint64_t>(nr_cp));
            REQUIRE(w.write_pod<uint32_t>(VK_COMMAND_BUFFER_LEVEL_PRIMARY));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkAllocateCommandBuffers, seq++), rr).vk_result ==
                    VK_SUCCESS);
            const auto ids = rr->read_array<uint64_t>(4u);
            REQUIRE(ids.has_value());
            nr_cb = (*ids)[0];
        }
        qiv::vk::QivVkCmdRecorder rec;
        REQUIRE(rec.begin(0u, nullptr));
        VkRenderPassBeginInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        bi.renderPass = reinterpret_cast<VkRenderPass>(static_cast<uintptr_t>(rp2_id));
        bi.framebuffer = reinterpret_cast<VkFramebuffer>(static_cast<uintptr_t>(fb2_id));
        bi.renderArea = {{0, 0}, {64u, 64u}};
        rec.cmd_begin_render_pass(&bi, VK_SUBPASS_CONTENTS_INLINE);
        REQUIRE(rec.end());
        const uint32_t next_before = s_next_subpass_calls.load(std::memory_order_acquire);
        const uint32_t end_before = s_end_rp_calls.load(std::memory_order_acquire);
        REQUIRE(w2_dispatch(dec, rec.build_blob_packet(nr_cb, seq++), rr).vk_result ==
                VK_ERROR_INITIALIZATION_FAILED);
        REQUIRE(s_next_subpass_calls.load(std::memory_order_acquire) == next_before + 1u);
        REQUIRE(s_end_rp_calls.load(std::memory_order_acquire) == end_before + 1u);
        dec.destroy_all();
    }

    // #59: pipeline barrier between suspended dynamic rendering passes rejected.
    {
        qiv::gfx::VulkanWireDecoder dec(make_svc());
        uint64_t seq = 1ULL;
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto fx = w2_setup_draw_state_fixture(dec, seq);
        qiv::vk::QivVkCmdRecorder rec;
        REQUIRE(rec.begin(0u, nullptr));
        VkRenderingInfo ri{};
        ri.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
        ri.flags = VK_RENDERING_SUSPENDING_BIT;
        ri.renderArea = {{0, 0}, {64u, 64u}};
        ri.layerCount = 1u;
        rec.cmd_begin_rendering(&ri);
        rec.cmd_end_rendering();
        rec.cmd_pipeline_barrier(
            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0u,
            0u, nullptr, 0u, nullptr, 0u, nullptr);
        REQUIRE(rec.end());
        const uint32_t bar_before = s_barrier_calls.load(std::memory_order_acquire);
        REQUIRE(w2_dispatch(dec, rec.build_blob_packet(fx.cb_id, seq++), rr).vk_result ==
                VK_ERROR_INITIALIZATION_FAILED);
        REQUIRE(s_barrier_calls.load(std::memory_order_acquire) == bar_before);
        dec.destroy_all();
    }

    // #60: vkCmdWaitEvents srcStageMask must exactly equal bitwise OR of set-event stage masks.
    {
        qiv::gfx::VulkanWireDecoder dec(make_svc());
        uint64_t seq = 1ULL;
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto fx = w2_setup_draw_state_fixture(dec, seq);
        uint64_t ev_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateEvent, seq++), rr).vk_result == VK_SUCCESS);
            REQUIRE(rr->read_pod(ev_id));
        }
        const VkEvent ev_h = reinterpret_cast<VkEvent>(static_cast<uintptr_t>(ev_id));
        {
            qiv::vk::QivVkCmdRecorder rec;
            REQUIRE(rec.begin(0u, nullptr));
            rec.cmd_set_event(ev_h, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT);
            rec.cmd_wait_events(1u, &ev_h, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0u, nullptr, 0u, nullptr, 0u, nullptr);
            REQUIRE(rec.end());
            REQUIRE(w2_dispatch(dec, rec.build_blob_packet(fx.cb_id, seq++), rr).vk_result == VK_SUCCESS);
        }
        {
            qiv::vk::QivVkCmdRecorder rec;
            REQUIRE(rec.begin(0u, nullptr));
            rec.cmd_set_event(ev_h, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT);
            rec.cmd_wait_events(1u, &ev_h,
                                VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT | VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT,
                                VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0u, nullptr, 0u, nullptr, 0u, nullptr);
            REQUIRE(rec.end());
            const uint32_t wait_before = s_wait_ev_calls.load(std::memory_order_acquire);
            REQUIRE(w2_dispatch(dec, rec.build_blob_packet(fx.cb_id, seq++), rr).vk_result ==
                    VK_ERROR_INITIALIZATION_FAILED);
            REQUIRE(s_wait_ev_calls.load(std::memory_order_acquire) == wait_before);
        }
        dec.destroy_all();
    }

    // #61 & #62: dynamic vertex stride >= attribute extent, and dynamic depthWriteEnable required when depthTest=true.
    {
        qiv::gfx::VulkanWireDecoder dec(make_svc());
        uint64_t seq = 1ULL;
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto fx = w2_setup_draw_state_fixture(dec, seq);
        uint64_t dyn_pipe_id = 0ULL;
        REQUIRE(create_custom_gfx_pipe(
                    dec, seq, fx.vs_id, fx.fs_id, fx.pl_id, fx.rp_id,
                    VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_POLYGON_MODE_FILL,
                    {{0u, 32u, VK_VERTEX_INPUT_RATE_VERTEX}},
                    {{0u, 0u, VK_FORMAT_R32G32B32A32_SFLOAT, 16u}}, // extent = 16 + 16 = 32
                    {static_cast<uint32_t>(VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE),
                     static_cast<uint32_t>(VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE),
                     static_cast<uint32_t>(VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE)},
                    &dyn_pipe_id) == VK_SUCCESS);
        const VkBuffer vb_h = reinterpret_cast<VkBuffer>(static_cast<uintptr_t>(fx.vbuf_id));
        const VkPipeline pipe_h = reinterpret_cast<VkPipeline>(static_cast<uintptr_t>(dyn_pipe_id));
        VkRenderPassBeginInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        bi.renderPass = reinterpret_cast<VkRenderPass>(static_cast<uintptr_t>(fx.rp_id));
        bi.framebuffer = reinterpret_cast<VkFramebuffer>(static_cast<uintptr_t>(fx.fb_id));
        bi.renderArea = {{0, 0}, {64u, 64u}};

        {
            qiv::vk::QivVkCmdRecorder rec;
            REQUIRE(rec.begin(0u, nullptr));
            rec.cmd_begin_render_pass(&bi, VK_SUBPASS_CONTENTS_INLINE);
            rec.cmd_bind_pipeline(VK_PIPELINE_BIND_POINT_GRAPHICS, pipe_h);
            const VkDeviceSize off = 0u;
            const VkDeviceSize stride_ok = 32u;
            rec.cmd_bind_vertex_buffers2(0u, 1u, &vb_h, &off, nullptr, &stride_ok);
            rec.cmd_set_depth_test_enable(VK_TRUE);
            rec.cmd_set_depth_write_enable(VK_FALSE);
            rec.cmd_draw(3u, 1u, 0u, 0u);
            rec.cmd_end_render_pass();
            REQUIRE(rec.end());
            const uint32_t d_before = s_draw_calls.load(std::memory_order_acquire);
            REQUIRE(w2_dispatch(dec, rec.build_blob_packet(fx.cb_id, seq++), rr).vk_result == VK_SUCCESS);
            REQUIRE(s_draw_calls.load(std::memory_order_acquire) == d_before + 1u);
        }
        {
            qiv::vk::QivVkCmdRecorder rec;
            REQUIRE(rec.begin(0u, nullptr));
            rec.cmd_begin_render_pass(&bi, VK_SUBPASS_CONTENTS_INLINE);
            rec.cmd_bind_pipeline(VK_PIPELINE_BIND_POINT_GRAPHICS, pipe_h);
            const VkDeviceSize off = 0u;
            const VkDeviceSize stride_bad = 20u;
            rec.cmd_bind_vertex_buffers2(0u, 1u, &vb_h, &off, nullptr, &stride_bad);
            rec.cmd_set_depth_test_enable(VK_TRUE);
            rec.cmd_set_depth_write_enable(VK_FALSE);
            rec.cmd_draw(3u, 1u, 0u, 0u);
            rec.cmd_end_render_pass();
            REQUIRE(rec.end());
            REQUIRE(w2_dispatch(dec, rec.build_blob_packet(fx.cb_id, seq++), rr).vk_result ==
                    VK_ERROR_INITIALIZATION_FAILED);
        }
        dec.destroy_all();

        qiv::gfx::VulkanWireDecoder dec2(make_svc());
        uint64_t seq2 = 1ULL;
        const auto fx2 = w2_setup_draw_state_fixture(dec2, seq2);
        uint64_t dyn_pipe2 = 0ULL;
        REQUIRE(create_custom_gfx_pipe(
                    dec2, seq2, fx2.vs_id, fx2.fs_id, fx2.pl_id, fx2.rp_id,
                    VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_POLYGON_MODE_FILL, {}, {},
                    {static_cast<uint32_t>(VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE),
                     static_cast<uint32_t>(VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE)},
                    &dyn_pipe2) == VK_SUCCESS);
        VkRenderPassBeginInfo bi2 = bi;
        bi2.renderPass = reinterpret_cast<VkRenderPass>(static_cast<uintptr_t>(fx2.rp_id));
        bi2.framebuffer = reinterpret_cast<VkFramebuffer>(static_cast<uintptr_t>(fx2.fb_id));
        qiv::vk::QivVkCmdRecorder rec2;
        REQUIRE(rec2.begin(0u, nullptr));
        rec2.cmd_begin_render_pass(&bi2, VK_SUBPASS_CONTENTS_INLINE);
        rec2.cmd_bind_pipeline(
            VK_PIPELINE_BIND_POINT_GRAPHICS, reinterpret_cast<VkPipeline>(static_cast<uintptr_t>(dyn_pipe2)));
        rec2.cmd_set_depth_test_enable(VK_TRUE);
        rec2.cmd_draw(3u, 1u, 0u, 0u);
        rec2.cmd_end_render_pass();
        REQUIRE(rec2.end());
        const uint32_t d_before2 = s_draw_calls.load(std::memory_order_acquire);
        REQUIRE(w2_dispatch(dec2, rec2.build_blob_packet(fx2.cb_id, seq2++), rr).vk_result ==
                VK_ERROR_INITIALIZATION_FAILED);
        REQUIRE(s_draw_calls.load(std::memory_order_acquire) == d_before2);
        dec2.destroy_all();
    }

    // #63: vkCmdSetDeviceMask(0) rejected, vkCmdSetDeviceMask(1) accepted.
    {
        qiv::gfx::VulkanWireDecoder dec(make_svc());
        uint64_t seq = 1ULL;
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto fx = w2_setup_draw_state_fixture(dec, seq);
        {
            qiv::vk::QivVkCmdRecorder rec;
            REQUIRE(rec.begin(0u, nullptr));
            rec.cmd_set_device_mask(1u);
            REQUIRE(rec.end());
            const uint32_t dm_before = s_dev_mask_calls.load(std::memory_order_acquire);
            REQUIRE(w2_dispatch(dec, rec.build_blob_packet(fx.cb_id, seq++), rr).vk_result == VK_SUCCESS);
            REQUIRE(s_dev_mask_calls.load(std::memory_order_acquire) == dm_before + 1u);
        }
        {
            qiv::vk::QivVkCmdRecorder rec;
            REQUIRE(rec.begin(0u, nullptr));
            rec.cmd_set_device_mask(0u);
            REQUIRE(rec.end());
            const uint32_t dm_before = s_dev_mask_calls.load(std::memory_order_acquire);
            REQUIRE(w2_dispatch(dec, rec.build_blob_packet(fx.cb_id, seq++), rr).vk_result ==
                    VK_ERROR_INITIALIZATION_FAILED);
            REQUIRE(s_dev_mask_calls.load(std::memory_order_acquire) == dm_before);
        }
        dec.destroy_all();
    }

    // #64: POINT_LIST or POLYGON_MODE_POINT without PointSize write in Vertex shader rejected.
    {
        qiv::gfx::VulkanWireDecoder dec(make_svc());
        uint64_t seq = 1ULL;
        const auto fx = w2_setup_draw_state_fixture(dec, seq);
        REQUIRE(create_custom_gfx_pipe(
                    dec, seq, fx.vs_id, fx.fs_id, fx.pl_id, fx.rp_id,
                    VK_PRIMITIVE_TOPOLOGY_POINT_LIST, VK_POLYGON_MODE_FILL, {}, {}, {}, nullptr) ==
                VK_ERROR_INITIALIZATION_FAILED);
        dec.destroy_all();

        qiv::gfx::VulkanWireDecoder dec2(make_svc());
        uint64_t seq2 = 1ULL;
        const auto fx2 = w2_setup_draw_state_fixture(dec2, seq2);
        REQUIRE(create_custom_gfx_pipe(
                    dec2, seq2, fx2.vs_id, fx2.fs_id, fx2.pl_id, fx2.rp_id,
                    VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_POLYGON_MODE_POINT, {}, {}, {}, nullptr) ==
                VK_ERROR_INITIALIZATION_FAILED);
        dec2.destroy_all();
    }

    // #66: VK_DEPENDENCY_VIEW_LOCAL_BIT rejected in non-multiview RenderPass.
    {
        qiv::gfx::VulkanWireDecoder dec(make_svc());
        uint64_t seq = 1ULL;
        std::optional<qiv::gfx::VkWireReader> rr;
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_array<qiv::gfx::vk_wire::WireAttachmentDescription>(nullptr, 0u));
        REQUIRE(w.write_pod<uint32_t>(1u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(VK_PIPELINE_BIND_POINT_GRAPHICS));
        REQUIRE(w.write_array<qiv::gfx::vk_wire::WireAttachmentRef>(nullptr, 0u));
        REQUIRE(w.write_array<qiv::gfx::vk_wire::WireAttachmentRef>(nullptr, 0u));
        REQUIRE(w.write_array<qiv::gfx::vk_wire::WireAttachmentRef>(nullptr, 0u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod(qiv::gfx::vk_wire::WireAttachmentRef{VK_ATTACHMENT_UNUSED, 0u}));
        REQUIRE(w.write_array<uint32_t>(nullptr, 0u));
        const qiv::gfx::vk_wire::WireSubpassDependency dep{
            0u, 0u,
            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
            0u, 0u,
            VK_DEPENDENCY_VIEW_LOCAL_BIT};
        REQUIRE(w.write_array(&dep, 1u));
        REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateRenderPass, seq++), rr).vk_result ==
                VK_ERROR_INITIALIZATION_FAILED);
        dec.destroy_all();
    }

    // #67: vkCmdBeginRendering layerCount > maxFramebufferLayers rejected even when viewMask != 0.
    {
        auto svc = make_svc();
        svc.host_caps.vk11_feature_bits = qiv::gfx::kVk11FeatMultiview;
        qiv::gfx::VulkanWireDecoder dec(svc);
        uint64_t seq = 1ULL;
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto fx = w2_setup_draw_state_fixture(dec, seq);
        qiv::vk::QivVkCmdRecorder rec;
        REQUIRE(rec.begin(0u, nullptr));
        VkRenderingInfo ri{};
        ri.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
        ri.renderArea = {{0, 0}, {64u, 64u}};
        ri.layerCount = 65u; // > maxFramebufferLayers (64)
        ri.viewMask = 1u;
        rec.cmd_begin_rendering(&ri);
        rec.cmd_end_rendering();
        REQUIRE(rec.end());
        REQUIRE(w2_dispatch(dec, rec.build_blob_packet(fx.cb_id, seq++), rr).vk_result ==
                VK_ERROR_INITIALIZATION_FAILED);
        dec.destroy_all();
    }

    REQUIRE(live_handles.load(std::memory_order_acquire) == 0u);
    REQUIRE(reg->global_handles.load(std::memory_order_acquire) == 0u);
}

TEST_CASE("S6.3 Round-3 oracle findings #68-#73 are rejected before reaching host driver",
          "[gfx][vulkan][hardening]") {
    W2MockState state{};
    g_w2_mock = &state;
    auto mock_vk = make_w2_mock_dispatch();
    mock_vk.vkGetPhysicalDeviceFormatProperties =
        [](VkPhysicalDevice, VkFormat, VkFormatProperties* props) {
            props->linearTilingFeatures =
                VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT |
                VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
            props->optimalTilingFeatures =
                VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT |
                VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT |
                VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT;
            props->bufferFeatures =
                VK_FORMAT_FEATURE_UNIFORM_TEXEL_BUFFER_BIT | VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT;
        };
    mock_vk.vkGetBufferMemoryRequirements =
        [](VkDevice, VkBuffer, VkMemoryRequirements* reqs) {
            reqs->size = 256u;
            reqs->alignment = 16u;
            reqs->memoryTypeBits = 3u;
        };
    mock_vk.vkGetImageMemoryRequirements =
        [](VkDevice, VkImage, VkMemoryRequirements* reqs) {
            reqs->size = 4096u;
            reqs->alignment = 64u;
            reqs->memoryTypeBits = 3u;
        };
    mock_vk.vkCmdPipelineBarrier =
        [](VkCommandBuffer, VkPipelineStageFlags, VkPipelineStageFlags, VkDependencyFlags,
           uint32_t, const VkMemoryBarrier*, uint32_t, const VkBufferMemoryBarrier*,
           uint32_t, const VkImageMemoryBarrier*) {};

    auto reg = std::make_shared<qiv::gfx::VulkanSessionRegistry>();
    std::atomic<uint32_t> live_handles{0u};
    auto make_svc = [&]() {
        qiv::gfx::VulkanHostServices svc{};
        svc.physical_device = reinterpret_cast<VkPhysicalDevice>(static_cast<uintptr_t>(0x6400u));
        svc.device = reinterpret_cast<VkDevice>(static_cast<uintptr_t>(0x6401u));
        svc.queue = reinterpret_cast<VkQueue>(static_cast<uintptr_t>(0x6402u));
        svc.vk = &mock_vk;
        svc.device_local_type_index = 0u;
        svc.host_coherent_type_index = 1u;
        svc.device_local_type_mask = 1u;
        svc.host_coherent_type_mask = 2u;
        svc.memory_properties.memoryTypeCount = 2u;
        svc.memory_properties.memoryTypes[0].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
        svc.memory_properties.memoryTypes[1].propertyFlags =
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        svc.live_vk_handles = &live_handles;
        svc.session_registry = reg;
        svc.host_caps.api_version = VK_API_VERSION_1_2;
        svc.has_device_limits = true;
        svc.device_limits.maxColorAttachments = 8u;
        svc.device_limits.maxFramebufferLayers = 64u;
        svc.device_limits.maxViewports = 16u;
        svc.device_limits.maxViewportDimensions[0] = 4096u;
        svc.device_limits.maxViewportDimensions[1] = 4096u;
        svc.device_limits.viewportBoundsRange[0] = -8192.0f;
        svc.device_limits.viewportBoundsRange[1] = 8192.0f;
        svc.device_limits.maxVertexInputBindings = 16u;
        svc.device_limits.maxVertexInputAttributes = 16u;
        svc.device_limits.maxVertexInputAttributeOffset = 2048u;
        svc.device_limits.maxVertexInputBindingStride = 2048u;
        svc.device_limits.maxUniformBufferRange = 65536u;
        svc.device_limits.maxStorageBufferRange = 65536u;
        svc.device_limits.minUniformBufferOffsetAlignment = 16u;
        svc.device_limits.minStorageBufferOffsetAlignment = 16u;
        svc.device_limits.maxPerStageDescriptorStorageImages = 16u;
        svc.device_limits.maxDescriptorSetStorageImages = 16u;
        svc.device_limits.maxPerStageDescriptorUniformBuffers = 16u;
        svc.device_limits.maxDescriptorSetUniformBuffers = 16u;
        svc.device_limits.maxPerStageResources = 64u;
        svc.device_limits.maxBoundDescriptorSets = 8u;
        svc.device_limits.maxComputeWorkGroupCount[0] = 65535u;
        svc.device_limits.maxComputeWorkGroupCount[1] = 65535u;
        svc.device_limits.maxComputeWorkGroupCount[2] = 65535u;
        svc.device_limits.maxComputeWorkGroupSize[0] = 128u;
        svc.device_limits.maxComputeWorkGroupSize[1] = 128u;
        svc.device_limits.maxComputeWorkGroupSize[2] = 64u;
        svc.device_limits.maxComputeWorkGroupInvocations = 128u;
        svc.device_limits.framebufferColorSampleCounts = VK_SAMPLE_COUNT_1_BIT;
        svc.device_limits.framebufferDepthSampleCounts = VK_SAMPLE_COUNT_1_BIT;
        svc.device_limits.framebufferStencilSampleCounts = VK_SAMPLE_COUNT_1_BIT;
        return svc;
    };

    auto create_buf = [](qiv::gfx::VulkanWireDecoder& dec, uint64_t& seq, uint64_t size, uint32_t usage) {
        std::optional<qiv::gfx::VkWireReader> rr;
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(usage));
        REQUIRE(w.write_pod<uint64_t>(size));
        REQUIRE(w.write_pod<uint32_t>(VK_SHARING_MODE_EXCLUSIVE));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateBuffer, seq++), rr).vk_result == VK_SUCCESS);
        uint64_t id = 0ULL;
        REQUIRE(rr->read_pod(id));
        return id;
    };

    // #68 & #71: dedicated allocation size >= mem_req_size, and dedicated memory must bind only to its
    // dedicated resource at offset 0.
    {
        // #68: dedicated allocation smaller than mem_req_size (256) rejected.
        qiv::gfx::VulkanWireDecoder dec(make_svc());
        uint64_t seq = 1ULL;
        std::optional<qiv::gfx::VkWireReader> rr;
        const uint64_t buf1 = create_buf(dec, seq, 128u, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(128u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(1u));
        REQUIRE(w.write_pod<uint64_t>(buf1));
        REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkAllocateMemory, seq++), rr).vk_result ==
                VK_ERROR_INITIALIZATION_FAILED);
        dec.destroy_all();
    }
    {
        // #71a: binding dedicated memory to a different buffer rejected.
        qiv::gfx::VulkanWireDecoder dec(make_svc());
        uint64_t seq = 1ULL;
        std::optional<qiv::gfx::VkWireReader> rr;
        const uint64_t buf1 = create_buf(dec, seq, 128u, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
        const uint64_t buf2 = create_buf(dec, seq, 128u, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
        uint64_t ded_mem = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint64_t>(512u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint64_t>(buf1));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkAllocateMemory, seq++), rr).vk_result == VK_SUCCESS);
            REQUIRE(rr->read_pod(ded_mem));
        }
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(buf2));
        REQUIRE(w.write_pod<uint64_t>(ded_mem));
        REQUIRE(w.write_pod<uint64_t>(0u));
        REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkBindBufferMemory, seq++), rr).vk_result ==
                VK_ERROR_INITIALIZATION_FAILED);
        dec.destroy_all();
    }
    {
        // #71b: binding dedicated memory to matching buffer with non-zero offset rejected.
        qiv::gfx::VulkanWireDecoder dec(make_svc());
        uint64_t seq = 1ULL;
        std::optional<qiv::gfx::VkWireReader> rr;
        const uint64_t buf1 = create_buf(dec, seq, 128u, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
        uint64_t ded_mem = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint64_t>(512u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint64_t>(buf1));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkAllocateMemory, seq++), rr).vk_result == VK_SUCCESS);
            REQUIRE(rr->read_pod(ded_mem));
        }
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(buf1));
        REQUIRE(w.write_pod<uint64_t>(ded_mem));
        REQUIRE(w.write_pod<uint64_t>(64u));
        REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkBindBufferMemory, seq++), rr).vk_result ==
                VK_ERROR_INITIALIZATION_FAILED);
        dec.destroy_all();
    }
    {
        // Valid dedicated alloc + bind to matching buffer at offset 0 succeeds.
        qiv::gfx::VulkanWireDecoder dec(make_svc());
        uint64_t seq = 1ULL;
        std::optional<qiv::gfx::VkWireReader> rr;
        const uint64_t buf1 = create_buf(dec, seq, 128u, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
        uint64_t ded_mem = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint64_t>(512u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint64_t>(buf1));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkAllocateMemory, seq++), rr).vk_result == VK_SUCCESS);
            REQUIRE(rr->read_pod(ded_mem));
        }
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(buf1));
        REQUIRE(w.write_pod<uint64_t>(ded_mem));
        REQUIRE(w.write_pod<uint64_t>(0u));
        REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkBindBufferMemory, seq++), rr).vk_result == VK_SUCCESS);
        dec.destroy_all();
    }

    // #69: SPIR-V OpExtInstImport outside allowlist (e.g. TOSA.001000.1) is rejected before host driver.
    {
        const std::vector<uint32_t> spv_tosa = {
            0x07230203u, 0x00010300u, 0u, 8u, 0u,
            (2u << 16u) | 17u, 1u,
            (6u << 16u) | 11u, 1u, 0x41534F54u, 0x3130302Eu, 0x2E303030u, 0x31u,
            (3u << 16u) | 14u, 0u, 1u,
            (5u << 16u) | 15u, 5u, 4u, 0x6E69616Du, 0u,
            (6u << 16u) | 16u, 4u, 17u, 1u, 1u, 1u,
            (2u << 16u) | 19u, 2u,
            (3u << 16u) | 33u, 3u, 2u,
            (5u << 16u) | 54u, 2u, 4u, 0u, 3u,
            (2u << 16u) | 248u, 5u,
            (1u << 16u) | 253u,
            (1u << 16u) | 56u,
        };
        const auto vres = qiv::gfx::validate_guest_spirv(spv_tosa, VK_API_VERSION_1_2);
        if (vres.valid) {
            REQUIRE(vres.static_use.ext_inst_imports == std::vector<std::string>{"TOSA.001000.1"});
        }
        qiv::gfx::VulkanWireDecoder dec(make_svc());
        uint64_t seq = 1ULL;
        std::optional<qiv::gfx::VkWireReader> rr;
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_bytes(reinterpret_cast<const uint8_t*>(spv_tosa.data()), spv_tosa.size() * sizeof(uint32_t)));
        REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateShaderModule, seq++), rr).vk_result ==
                VK_ERROR_INITIALIZATION_FAILED);
        dec.destroy_all();
    }

    // #72: RenderPass attachment with loadOp=CLEAR cannot have a read-only layout on first subpass use.
    {
        qiv::gfx::VulkanWireDecoder dec(make_svc());
        uint64_t seq = 1ULL;
        std::optional<qiv::gfx::VkWireReader> rr;
        auto make_rp = [&](uint32_t sp0_layout, bool add_sp1_ro) -> VkResult {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            const qiv::gfx::vk_wire::WireAttachmentDescription att{
                0u, VK_FORMAT_R8G8B8A8_UNORM, VK_SAMPLE_COUNT_1_BIT,
                VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE,
                VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE,
                VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            REQUIRE(w.write_array(&att, 1u));
            REQUIRE(w.write_pod<uint32_t>(add_sp1_ro ? 2u : 1u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(VK_PIPELINE_BIND_POINT_GRAPHICS));
            if (sp0_layout == static_cast<uint32_t>(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)) {
                const qiv::gfx::vk_wire::WireAttachmentRef in_ref{0u, sp0_layout};
                REQUIRE(w.write_array(&in_ref, 1u));
                REQUIRE(w.write_array<qiv::gfx::vk_wire::WireAttachmentRef>(nullptr, 0u));
            } else {
                REQUIRE(w.write_array<qiv::gfx::vk_wire::WireAttachmentRef>(nullptr, 0u));
                const qiv::gfx::vk_wire::WireAttachmentRef col_ref{0u, sp0_layout};
                REQUIRE(w.write_array(&col_ref, 1u));
            }
            REQUIRE(w.write_array<qiv::gfx::vk_wire::WireAttachmentRef>(nullptr, 0u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod(qiv::gfx::vk_wire::WireAttachmentRef{VK_ATTACHMENT_UNUSED, 0u}));
            REQUIRE(w.write_array<uint32_t>(nullptr, 0u));
            if (add_sp1_ro) {
                REQUIRE(w.write_pod<uint32_t>(0u));
                REQUIRE(w.write_pod<uint32_t>(VK_PIPELINE_BIND_POINT_GRAPHICS));
                const qiv::gfx::vk_wire::WireAttachmentRef in_ref{0u, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                REQUIRE(w.write_array(&in_ref, 1u));
                REQUIRE(w.write_array<qiv::gfx::vk_wire::WireAttachmentRef>(nullptr, 0u));
                REQUIRE(w.write_array<qiv::gfx::vk_wire::WireAttachmentRef>(nullptr, 0u));
                REQUIRE(w.write_pod<uint32_t>(0u));
                REQUIRE(w.write_pod(qiv::gfx::vk_wire::WireAttachmentRef{VK_ATTACHMENT_UNUSED, 0u}));
                REQUIRE(w.write_array<uint32_t>(nullptr, 0u));
            }
            REQUIRE(w.write_array<qiv::gfx::vk_wire::WireSubpassDependency>(nullptr, 0u));
            return static_cast<VkResult>(
                w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateRenderPass, seq++), rr).vk_result);
        };
        REQUIRE(make_rp(VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, true) == VK_SUCCESS);
        REQUIRE(make_rp(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, false) == VK_ERROR_INITIALIZATION_FAILED);
        dec.destroy_all();
    }

    // #73: vkUpdateDescriptorSets rejects unbound buffer on non-null physical device and accepts bound buffer.
    {
        qiv::gfx::VulkanWireDecoder dec(make_svc());
        uint64_t seq = 1ULL;
        std::optional<qiv::gfx::VkWireReader> rr;
        const uint64_t unbound_buf = create_buf(dec, seq, 256u, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
        const uint64_t bound_buf = create_buf(dec, seq, 256u, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
        uint64_t mem_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint64_t>(256u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint64_t>(0ULL));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkAllocateMemory, seq++), rr).vk_result == VK_SUCCESS);
            REQUIRE(rr->read_pod(mem_id));
        }
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint64_t>(bound_buf));
            REQUIRE(w.write_pod<uint64_t>(mem_id));
            REQUIRE(w.write_pod<uint64_t>(0u));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkBindBufferMemory, seq++), rr).vk_result == VK_SUCCESS);
        }
        uint64_t dsl_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(VK_SHADER_STAGE_COMPUTE_BIT));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateDescriptorSetLayout, seq++), rr).vk_result ==
                    VK_SUCCESS);
            REQUIRE(rr->read_pod(dsl_id));
        }
        uint64_t dpool_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            const qiv::gfx::vk_wire::WireDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1u};
            REQUIRE(w.write_array(&ps, 1u));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateDescriptorPool, seq++), rr).vk_result ==
                    VK_SUCCESS);
            REQUIRE(rr->read_pod(dpool_id));
        }
        uint64_t dset_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint64_t>(dpool_id));
            REQUIRE(w.write_array(&dsl_id, 1u));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkAllocateDescriptorSets, seq++), rr).vk_result ==
                    VK_SUCCESS);
            const auto ids = rr->read_array<uint64_t>(4u);
            REQUIRE(ids.has_value());
            dset_id = (*ids)[0];
        }
        auto write_buf_desc = [&](uint64_t bid) -> VkResult {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint64_t>(dset_id));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod(qiv::gfx::vk_wire::WireDescriptorBufferInfo{bid, 0u, 256u}));
            REQUIRE(w.write_pod<uint32_t>(0u));
            return static_cast<VkResult>(
                w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkUpdateDescriptorSets, seq++), rr).vk_result);
        };
        REQUIRE(write_buf_desc(bound_buf) == VK_SUCCESS);
        REQUIRE(write_buf_desc(unbound_buf) == VK_ERROR_INITIALIZATION_FAILED);
        dec.destroy_all();
    }

    // #70: Compute dispatch with an image descriptor whose layout disagrees with CbImageLayoutTracker is rejected.
    {
        qiv::gfx::VulkanWireDecoder dec(make_svc());
        uint64_t seq = 1ULL;
        std::optional<qiv::gfx::VkWireReader> rr;
        const std::vector<uint32_t> spv_img_comp = {
            0x07230203u, 0x00010300u, 0u, 12u, 0u,
            (2u << 16u) | 17u, 1u,
            (3u << 16u) | 14u, 0u, 1u,
            (5u << 16u) | 15u, 5u, 4u, 0x6E69616Du, 0u,
            (6u << 16u) | 16u, 4u, 17u, 1u, 1u, 1u,
            (4u << 16u) | 71u, 9u, 34u, 0u,
            (4u << 16u) | 71u, 9u, 33u, 0u,
            (2u << 16u) | 19u, 2u,
            (3u << 16u) | 33u, 3u, 2u,
            (3u << 16u) | 22u, 6u, 32u,
            (9u << 16u) | 25u, 7u, 6u, 1u, 0u, 0u, 0u, 2u, 4u,
            (4u << 16u) | 32u, 8u, 0u, 7u,
            (4u << 16u) | 59u, 8u, 9u, 0u,
            (5u << 16u) | 54u, 2u, 4u, 0u, 3u,
            (2u << 16u) | 248u, 5u,
            (4u << 16u) | 61u, 7u, 10u, 9u,
            (1u << 16u) | 253u,
            (1u << 16u) | 56u,
        };
        uint64_t sm_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_bytes(
                reinterpret_cast<const uint8_t*>(spv_img_comp.data()), spv_img_comp.size() * sizeof(uint32_t)));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateShaderModule, seq++), rr).vk_result ==
                    VK_SUCCESS);
            REQUIRE(rr->read_pod(sm_id));
        }
        uint64_t img_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_TYPE_2D));
            REQUIRE(w.write_pod<uint32_t>(VK_FORMAT_R8G8B8A8_UNORM));
            REQUIRE(w.write_pod<uint32_t>(16u));
            REQUIRE(w.write_pod<uint32_t>(16u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(VK_SAMPLE_COUNT_1_BIT));
            REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_TILING_OPTIMAL));
            REQUIRE(w.write_pod<uint32_t>(
                VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT));
            REQUIRE(w.write_pod<uint32_t>(VK_SHARING_MODE_EXCLUSIVE));
            REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_LAYOUT_UNDEFINED));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateImage, seq++), rr).vk_result == VK_SUCCESS);
            REQUIRE(rr->read_pod(img_id));
        }
        uint64_t imem_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint64_t>(4096u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint64_t>(0ULL));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkAllocateMemory, seq++), rr).vk_result == VK_SUCCESS);
            REQUIRE(rr->read_pod(imem_id));
        }
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint64_t>(img_id));
            REQUIRE(w.write_pod<uint64_t>(imem_id));
            REQUIRE(w.write_pod<uint64_t>(0u));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkBindImageMemory, seq++), rr).vk_result == VK_SUCCESS);
        }
        uint64_t iv_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint64_t>(img_id));
            REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_VIEW_TYPE_2D));
            REQUIRE(w.write_pod<uint32_t>(VK_FORMAT_R8G8B8A8_UNORM));
            REQUIRE(w.write_pod<uint32_t>(VK_COMPONENT_SWIZZLE_IDENTITY));
            REQUIRE(w.write_pod<uint32_t>(VK_COMPONENT_SWIZZLE_IDENTITY));
            REQUIRE(w.write_pod<uint32_t>(VK_COMPONENT_SWIZZLE_IDENTITY));
            REQUIRE(w.write_pod<uint32_t>(VK_COMPONENT_SWIZZLE_IDENTITY));
            REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_ASPECT_COLOR_BIT));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateImageView, seq++), rr).vk_result == VK_SUCCESS);
            REQUIRE(rr->read_pod(iv_id));
        }
        uint64_t dsl_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(VK_DESCRIPTOR_TYPE_STORAGE_IMAGE));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(VK_SHADER_STAGE_COMPUTE_BIT));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateDescriptorSetLayout, seq++), rr).vk_result ==
                    VK_SUCCESS);
            REQUIRE(rr->read_pod(dsl_id));
        }
        uint64_t pl_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_array(&dsl_id, 1u));
            REQUIRE(w.write_array<qiv::gfx::vk_wire::WirePushConstantRange>(nullptr, 0u));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreatePipelineLayout, seq++), rr).vk_result ==
                    VK_SUCCESS);
            REQUIRE(rr->read_pod(pl_id));
        }
        uint64_t pipe_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint64_t>(0ULL));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(VK_SHADER_STAGE_COMPUTE_BIT));
            REQUIRE(w.write_pod<uint64_t>(sm_id));
            REQUIRE(w.write_string("main"));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint64_t>(pl_id));
            REQUIRE(w.write_pod<uint64_t>(0ULL));
            REQUIRE(w.write_pod<int32_t>(-1));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateComputePipelines, seq++), rr).vk_result ==
                    VK_SUCCESS);
            const auto ids = rr->read_array<uint64_t>(4u);
            REQUIRE(ids.has_value());
            pipe_id = (*ids)[0];
        }
        uint64_t dpool_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            const qiv::gfx::vk_wire::WireDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u};
            REQUIRE(w.write_array(&ps, 1u));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateDescriptorPool, seq++), rr).vk_result ==
                    VK_SUCCESS);
            REQUIRE(rr->read_pod(dpool_id));
        }
        uint64_t dset_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint64_t>(dpool_id));
            REQUIRE(w.write_array(&dsl_id, 1u));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkAllocateDescriptorSets, seq++), rr).vk_result ==
                    VK_SUCCESS);
            const auto ids = rr->read_array<uint64_t>(4u);
            REQUIRE(ids.has_value());
            dset_id = (*ids)[0];
        }
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint64_t>(dset_id));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(VK_DESCRIPTOR_TYPE_STORAGE_IMAGE));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod(qiv::gfx::vk_wire::WireDescriptorImageInfo{0ULL, iv_id, VK_IMAGE_LAYOUT_GENERAL}));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkUpdateDescriptorSets, seq++), rr).vk_result ==
                    VK_SUCCESS);
        }
        uint64_t cp_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateCommandPool, seq++), rr).vk_result == VK_SUCCESS);
            REQUIRE(rr->read_pod(cp_id));
        }
        uint64_t cb_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint64_t>(cp_id));
            REQUIRE(w.write_pod<uint32_t>(VK_COMMAND_BUFFER_LEVEL_PRIMARY));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkAllocateCommandBuffers, seq++), rr).vk_result ==
                    VK_SUCCESS);
            const auto ids = rr->read_array<uint64_t>(4u);
            REQUIRE(ids.has_value());
            cb_id = (*ids)[0];
        }
        const VkImage img_h = reinterpret_cast<VkImage>(static_cast<uintptr_t>(img_id));
        const VkPipeline pipe_h = reinterpret_cast<VkPipeline>(static_cast<uintptr_t>(pipe_id));
        const VkPipelineLayout pl_h = reinterpret_cast<VkPipelineLayout>(static_cast<uintptr_t>(pl_id));
        const VkDescriptorSet dset_h = reinterpret_cast<VkDescriptorSet>(static_cast<uintptr_t>(dset_id));

        {
            qiv::vk::QivVkCmdRecorder rec;
            REQUIRE(rec.begin(0u, nullptr));
            VkImageMemoryBarrier b{};
            b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
            b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.image = img_h;
            b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
            rec.cmd_pipeline_barrier(
                VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u,
                0u, nullptr, 0u, nullptr, 1u, &b);
            rec.cmd_bind_pipeline(VK_PIPELINE_BIND_POINT_COMPUTE, pipe_h);
            rec.cmd_bind_descriptor_sets(VK_PIPELINE_BIND_POINT_COMPUTE, pl_h, 0u, 1u, &dset_h, 0u, nullptr);
            rec.cmd_dispatch(1u, 1u, 1u);
            REQUIRE(rec.end());
            REQUIRE(w2_dispatch(dec, rec.build_blob_packet(cb_id, seq++), rr).vk_result == VK_SUCCESS);
        }
        {
            qiv::vk::QivVkCmdRecorder rec;
            REQUIRE(rec.begin(0u, nullptr));
            VkImageMemoryBarrier b{};
            b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.image = img_h;
            b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
            rec.cmd_pipeline_barrier(
                VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0u,
                0u, nullptr, 0u, nullptr, 1u, &b);
            rec.cmd_bind_pipeline(VK_PIPELINE_BIND_POINT_COMPUTE, pipe_h);
            rec.cmd_bind_descriptor_sets(VK_PIPELINE_BIND_POINT_COMPUTE, pl_h, 0u, 1u, &dset_h, 0u, nullptr);
            rec.cmd_dispatch(1u, 1u, 1u);
            REQUIRE(rec.end());
            REQUIRE(w2_dispatch(dec, rec.build_blob_packet(cb_id, seq++), rr).vk_result ==
                    VK_ERROR_INITIALIZATION_FAILED);
        }
        dec.destroy_all();
    }

    // #80: VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT with non-fragment stageFlags rejected, fragment accepted.
    {
        qiv::gfx::VulkanWireDecoder dec(make_svc());
        uint64_t seq = 1ULL;
        std::optional<qiv::gfx::VkWireReader> rr;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(VK_SHADER_STAGE_FRAGMENT_BIT));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateDescriptorSetLayout, seq++), rr).vk_result ==
                    VK_SUCCESS);
        }
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(VK_SHADER_STAGE_VERTEX_BIT));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateDescriptorSetLayout, seq++), rr).vk_result ==
                    VK_ERROR_INITIALIZATION_FAILED);
        }
        dec.destroy_all();
    }

    // #76: Pipeline creation rejects SPIR-V resource kind mismatched with DescriptorSetLayout descriptorType.
    {
        qiv::gfx::VulkanWireDecoder dec(make_svc());
        uint64_t seq = 1ULL;
        std::optional<qiv::gfx::VkWireReader> rr;
        const std::vector<uint32_t> spv_storage_img = {
            0x07230203u, 0x00010300u, 0u, 12u, 0u,
            (2u << 16u) | 17u, 1u,
            (3u << 16u) | 14u, 0u, 1u,
            (5u << 16u) | 15u, 5u, 4u, 0x6E69616Du, 0u,
            (6u << 16u) | 16u, 4u, 17u, 1u, 1u, 1u,
            (4u << 16u) | 71u, 9u, 34u, 0u,
            (4u << 16u) | 71u, 9u, 33u, 0u,
            (2u << 16u) | 19u, 2u,
            (3u << 16u) | 33u, 3u, 2u,
            (3u << 16u) | 22u, 6u, 32u,
            (9u << 16u) | 25u, 7u, 6u, 1u, 0u, 0u, 0u, 2u, 4u,
            (4u << 16u) | 32u, 8u, 0u, 7u,
            (4u << 16u) | 59u, 8u, 9u, 0u,
            (5u << 16u) | 54u, 2u, 4u, 0u, 3u,
            (2u << 16u) | 248u, 5u,
            (4u << 16u) | 61u, 7u, 10u, 9u,
            (1u << 16u) | 253u,
            (1u << 16u) | 56u,
        };
        uint64_t sm_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_bytes(
                reinterpret_cast<const uint8_t*>(spv_storage_img.data()), spv_storage_img.size() * sizeof(uint32_t)));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateShaderModule, seq++), rr).vk_result ==
                    VK_SUCCESS);
            REQUIRE(rr->read_pod(sm_id));
        }
        uint64_t bad_dsl = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(VK_SHADER_STAGE_COMPUTE_BIT));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateDescriptorSetLayout, seq++), rr).vk_result ==
                    VK_SUCCESS);
            REQUIRE(rr->read_pod(bad_dsl));
        }
        uint64_t bad_pl = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_array(&bad_dsl, 1u));
            REQUIRE(w.write_array<qiv::gfx::vk_wire::WirePushConstantRange>(nullptr, 0u));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreatePipelineLayout, seq++), rr).vk_result ==
                    VK_SUCCESS);
            REQUIRE(rr->read_pod(bad_pl));
        }
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint64_t>(0ULL));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(VK_SHADER_STAGE_COMPUTE_BIT));
            REQUIRE(w.write_pod<uint64_t>(sm_id));
            REQUIRE(w.write_string("main"));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint64_t>(bad_pl));
            REQUIRE(w.write_pod<uint64_t>(0ULL));
            REQUIRE(w.write_pod<int32_t>(-1));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateComputePipelines, seq++), rr).vk_result ==
                    VK_ERROR_INITIALIZATION_FAILED);
        }
        dec.destroy_all();
    }

    // #74 & #78: PipelineBarrier inside dynamic rendering rejected; post-bind static state setter rejected.
    {
        auto svc = make_svc();
        svc.dynamic_rendering_enabled = true;
        qiv::gfx::VulkanWireDecoder dec(svc);
        uint64_t seq = 1ULL;
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto fx = w2_setup_draw_state_fixture(dec, seq);
        {
            qiv::vk::QivVkCmdRecorder rec;
            REQUIRE(rec.begin(0u, nullptr));
            VkRenderingInfo ri{};
            ri.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
            ri.renderArea = {{0, 0}, {64u, 64u}};
            ri.layerCount = 1u;
            rec.cmd_begin_rendering(&ri);
            rec.cmd_pipeline_barrier(
                VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0u,
                0u, nullptr, 0u, nullptr, 0u, nullptr);
            rec.cmd_end_rendering();
            REQUIRE(rec.end());
            REQUIRE(w2_dispatch(dec, rec.build_blob_packet(fx.cb_id, seq++), rr).vk_result ==
                    VK_ERROR_INITIALIZATION_FAILED);
        }
        dec.destroy_all();
    }
    {
        auto svc = make_svc();
        mock_vk.vkCmdSetViewport = [](VkCommandBuffer, uint32_t, uint32_t, const VkViewport*) {};
        qiv::gfx::VulkanWireDecoder dec(svc);
        uint64_t seq = 1ULL;
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto fx = w2_setup_draw_state_fixture(dec, seq);
        VkRenderPassBeginInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        bi.renderPass = reinterpret_cast<VkRenderPass>(static_cast<uintptr_t>(fx.rp_id));
        bi.framebuffer = reinterpret_cast<VkFramebuffer>(static_cast<uintptr_t>(fx.fb_id));
        bi.renderArea = {{0, 0}, {64u, 64u}};
        qiv::vk::QivVkCmdRecorder rec;
        REQUIRE(rec.begin(0u, nullptr));
        rec.cmd_begin_render_pass(&bi, VK_SUBPASS_CONTENTS_INLINE);
        rec.cmd_bind_pipeline(
            VK_PIPELINE_BIND_POINT_GRAPHICS,
            reinterpret_cast<VkPipeline>(static_cast<uintptr_t>(fx.gpipe_novb_id)));
        const VkViewport vp{0.0f, 0.0f, 64.0f, 64.0f, 0.0f, 1.0f};
        rec.cmd_set_viewport(0u, 1u, &vp); // static viewport pipeline -> #78 (08608)!
        rec.cmd_draw(3u, 1u, 0u, 0u);
        rec.cmd_end_render_pass();
        REQUIRE(rec.end());
        REQUIRE(w2_dispatch(dec, rec.build_blob_packet(fx.cb_id, seq++), rr).vk_result ==
                VK_ERROR_INITIALIZATION_FAILED);
        dec.destroy_all();
    }

    REQUIRE(live_handles.load(std::memory_order_acquire) == 0u);
    REQUIRE(reg->global_handles.load(std::memory_order_acquire) == 0u);
}

TEST_CASE("S6.3 Round-5..13 oracle findings #82-#106 are enforced before host driver",
          "[gfx][vulkan][hardening]") {
    static std::atomic<uint32_t> s_qp_get_calls{0u};
    static std::atomic<uint32_t> s_set_ev2_calls{0u};
    static std::atomic<uint32_t> s_bar2_calls{0u};
    static std::atomic<uint32_t> s_host_set_ev_calls{0u};
    static std::atomic<uint32_t> s_dev_mask_calls{0u};
    s_qp_get_calls.store(0u, std::memory_order_relaxed);
    s_set_ev2_calls.store(0u, std::memory_order_relaxed);
    s_bar2_calls.store(0u, std::memory_order_relaxed);
    s_host_set_ev_calls.store(0u, std::memory_order_relaxed);
    s_dev_mask_calls.store(0u, std::memory_order_relaxed);

    W2MockState state{};
    g_w2_mock = &state;
    auto mock_vk = make_w2_mock_dispatch();
    mock_vk.vkCmdSetDeviceMask = [](VkCommandBuffer, uint32_t) {
        s_dev_mask_calls.fetch_add(1u, std::memory_order_relaxed);
    };
    mock_vk.vkCmdPipelineBarrier = [](VkCommandBuffer, VkPipelineStageFlags, VkPipelineStageFlags,
                                      VkDependencyFlags, uint32_t, const VkMemoryBarrier*, uint32_t,
                                      const VkBufferMemoryBarrier*, uint32_t, const VkImageMemoryBarrier*) {};
    mock_vk.vkCmdClearAttachments = [](VkCommandBuffer, uint32_t, const VkClearAttachment*, uint32_t,
                                       const VkClearRect*) {};
    mock_vk.vkCmdClearColorImage = [](VkCommandBuffer, VkImage, VkImageLayout, const VkClearColorValue*,
                                      uint32_t, const VkImageSubresourceRange*) {};
    mock_vk.vkCmdCopyQueryPoolResults = [](VkCommandBuffer, VkQueryPool, uint32_t, uint32_t, VkBuffer,
                                           VkDeviceSize, VkDeviceSize, VkQueryResultFlags) {};
    mock_vk.vkCreateRenderPass2 = [](VkDevice, const VkRenderPassCreateInfo2*, const VkAllocationCallbacks*,
                                     VkRenderPass* out) {
        *out = reinterpret_cast<VkRenderPass>(static_cast<uintptr_t>(0x6530u));
        return VK_SUCCESS;
    };
    mock_vk.vkCmdBindVertexBuffers2 = [](VkCommandBuffer, uint32_t, uint32_t, const VkBuffer*,
                                         const VkDeviceSize*, const VkDeviceSize*, const VkDeviceSize*) {};
    mock_vk.vkCmdPipelineBarrier2 = [](VkCommandBuffer, const VkDependencyInfo*) {
        s_bar2_calls.fetch_add(1u, std::memory_order_relaxed);
    };
    mock_vk.vkSetEvent = [](VkDevice, VkEvent) {
        s_host_set_ev_calls.fetch_add(1u, std::memory_order_relaxed);
        return VK_SUCCESS;
    };
    mock_vk.vkResetEvent = [](VkDevice, VkEvent) { return VK_SUCCESS; };
    mock_vk.vkCreateQueryPool = [](VkDevice, const VkQueryPoolCreateInfo*, const VkAllocationCallbacks*,
                                   VkQueryPool* out) {
        *out = reinterpret_cast<VkQueryPool>(static_cast<uintptr_t>(0x6510u));
        return VK_SUCCESS;
    };
    mock_vk.vkDestroyQueryPool = [](VkDevice, VkQueryPool, const VkAllocationCallbacks*) {};
    mock_vk.vkGetQueryPoolResults = [](VkDevice, VkQueryPool, uint32_t, uint32_t, size_t, void*,
                                       VkDeviceSize, VkQueryResultFlags) {
        s_qp_get_calls.fetch_add(1u, std::memory_order_relaxed);
        return VK_SUCCESS;
    };
    mock_vk.vkCreateEvent = [](VkDevice, const VkEventCreateInfo*, const VkAllocationCallbacks*, VkEvent* out) {
        *out = reinterpret_cast<VkEvent>(static_cast<uintptr_t>(0x6520u));
        return VK_SUCCESS;
    };
    mock_vk.vkDestroyEvent = [](VkDevice, VkEvent, const VkAllocationCallbacks*) {};
    mock_vk.vkCmdSetEvent2 = [](VkCommandBuffer, VkEvent, const VkDependencyInfo*) {
        s_set_ev2_calls.fetch_add(1u, std::memory_order_relaxed);
    };

    auto reg = std::make_shared<qiv::gfx::VulkanSessionRegistry>();
    std::atomic<uint32_t> live_handles{0u};
    auto make_svc = [&]() {
        qiv::gfx::VulkanHostServices svc{};
        svc.physical_device = reinterpret_cast<VkPhysicalDevice>(static_cast<uintptr_t>(0x6500u));
        svc.device = reinterpret_cast<VkDevice>(static_cast<uintptr_t>(0x6501u));
        svc.queue = reinterpret_cast<VkQueue>(static_cast<uintptr_t>(0x6502u));
        svc.vk = &mock_vk;
        svc.device_local_type_index = 0u;
        svc.host_coherent_type_index = 1u;
        svc.device_local_type_mask = 1u;
        svc.host_coherent_type_mask = 2u;
        svc.memory_properties.memoryTypeCount = 2u;
        svc.memory_properties.memoryTypes[0].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
        svc.memory_properties.memoryTypes[1].propertyFlags =
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        svc.live_vk_handles = &live_handles;
        svc.session_registry = reg;
        svc.host_caps.api_version = VK_API_VERSION_1_3;
        svc.host_caps.vk13_feature_bits = qiv::gfx::kVk13FeatSynchronization2 | qiv::gfx::kVk13FeatDynamicRendering;
        svc.dynamic_rendering_enabled = true;
        svc.has_device_limits = true;
        svc.device_limits.maxColorAttachments = 8u;
        svc.device_limits.maxFramebufferLayers = 64u;
        svc.device_limits.maxViewports = 16u;
        svc.device_limits.maxViewportDimensions[0] = 4096u;
        svc.device_limits.maxViewportDimensions[1] = 4096u;
        svc.device_limits.viewportBoundsRange[0] = -8192.0f;
        svc.device_limits.viewportBoundsRange[1] = 8192.0f;
        svc.device_limits.maxVertexInputBindings = 16u;
        svc.device_limits.maxVertexInputAttributes = 16u;
        svc.device_limits.maxVertexInputAttributeOffset = 2048u;
        svc.device_limits.maxVertexInputBindingStride = 2048u;
        svc.device_limits.maxComputeWorkGroupCount[0] = 65535u;
        svc.device_limits.maxComputeWorkGroupCount[1] = 65535u;
        svc.device_limits.maxComputeWorkGroupCount[2] = 65535u;
        svc.device_limits.maxComputeWorkGroupSize[0] = 128u;
        svc.device_limits.maxComputeWorkGroupSize[1] = 128u;
        svc.device_limits.maxComputeWorkGroupSize[2] = 64u;
        svc.device_limits.maxComputeWorkGroupInvocations = 128u;
        svc.device_limits.framebufferColorSampleCounts = VK_SAMPLE_COUNT_1_BIT;
        svc.device_limits.framebufferDepthSampleCounts = VK_SAMPLE_COUNT_1_BIT;
        svc.device_limits.framebufferStencilSampleCounts = VK_SAMPLE_COUNT_1_BIT;
        return svc;
    };

    // #82: Excessive instanceCount (> 65536) and cumulative per-CB vertex budget rejected to prevent TDR DoS.
    {
        qiv::gfx::VulkanWireDecoder dec(make_svc());
        uint64_t seq = 1ULL;
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto fx = w2_setup_draw_state_fixture(dec, seq);
        VkRenderPassBeginInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        bi.renderPass = reinterpret_cast<VkRenderPass>(static_cast<uintptr_t>(fx.rp_id));
        bi.framebuffer = reinterpret_cast<VkFramebuffer>(static_cast<uintptr_t>(fx.fb_id));
        bi.renderArea = {{0, 0}, {64u, 64u}};
        qiv::vk::QivVkCmdRecorder rec;
        REQUIRE(rec.begin(0u, nullptr));
        rec.cmd_begin_render_pass(&bi, VK_SUBPASS_CONTENTS_INLINE);
        rec.cmd_bind_pipeline(
            VK_PIPELINE_BIND_POINT_GRAPHICS,
            reinterpret_cast<VkPipeline>(static_cast<uintptr_t>(fx.gpipe_novb_id)));
        rec.cmd_draw(3u, 4194305u, 0u, 0u); // 3 * 4.19M < 16M, but instanceCount > 65536 cap
        rec.cmd_end_render_pass();
        REQUIRE(rec.end());
        const uint32_t before = state.cmd_draw_calls.load(std::memory_order_acquire);
        REQUIRE(w2_dispatch(dec, rec.build_blob_packet(fx.cb_id, seq++), rr).vk_result ==
                VK_ERROR_INITIALIZATION_FAILED);
        REQUIRE(state.cmd_draw_calls.load(std::memory_order_acquire) == before);
        dec.destroy_all();
    }
    {
        // Cumulative per-CB vertex cap: 5 draws of 4M vertices (20M > 16M cap) rejected on the 5th draw.
        qiv::gfx::VulkanWireDecoder dec(make_svc());
        uint64_t seq = 1ULL;
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto fx = w2_setup_draw_state_fixture(dec, seq);
        VkRenderPassBeginInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        bi.renderPass = reinterpret_cast<VkRenderPass>(static_cast<uintptr_t>(fx.rp_id));
        bi.framebuffer = reinterpret_cast<VkFramebuffer>(static_cast<uintptr_t>(fx.fb_id));
        bi.renderArea = {{0, 0}, {64u, 64u}};
        qiv::vk::QivVkCmdRecorder rec;
        REQUIRE(rec.begin(0u, nullptr));
        rec.cmd_begin_render_pass(&bi, VK_SUBPASS_CONTENTS_INLINE);
        rec.cmd_bind_pipeline(
            VK_PIPELINE_BIND_POINT_GRAPHICS,
            reinterpret_cast<VkPipeline>(static_cast<uintptr_t>(fx.gpipe_novb_id)));
        for (int i = 0; i < 5; ++i) {
            rec.cmd_draw(4u * 1024u * 1024u, 1u, 0u, 0u);
        }
        rec.cmd_end_render_pass();
        REQUIRE(rec.end());
        REQUIRE(w2_dispatch(dec, rec.build_blob_packet(fx.cb_id, seq++), rr).vk_result ==
                VK_ERROR_INITIALIZATION_FAILED);
        dec.destroy_all();
    }

    // #83: Primary CB inside VK_SUBPASS_CONTENTS_SECONDARY_COMMAND_BUFFERS rejects vkCmdBindPipeline / state setters.
    {
        qiv::gfx::VulkanWireDecoder dec(make_svc());
        uint64_t seq = 1ULL;
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto fx = w2_setup_draw_state_fixture(dec, seq);
        VkRenderPassBeginInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        bi.renderPass = reinterpret_cast<VkRenderPass>(static_cast<uintptr_t>(fx.rp_id));
        bi.framebuffer = reinterpret_cast<VkFramebuffer>(static_cast<uintptr_t>(fx.fb_id));
        bi.renderArea = {{0, 0}, {64u, 64u}};
        qiv::vk::QivVkCmdRecorder rec;
        REQUIRE(rec.begin(0u, nullptr));
        rec.cmd_begin_render_pass(&bi, VK_SUBPASS_CONTENTS_SECONDARY_COMMAND_BUFFERS);
        rec.cmd_bind_pipeline(
            VK_PIPELINE_BIND_POINT_GRAPHICS,
            reinterpret_cast<VkPipeline>(static_cast<uintptr_t>(fx.gpipe_novb_id)));
        rec.cmd_end_render_pass();
        REQUIRE(rec.end());
        REQUIRE(w2_dispatch(dec, rec.build_blob_packet(fx.cb_id, seq++), rr).vk_result ==
                VK_ERROR_INITIALIZATION_FAILED);
        dec.destroy_all();
    }

    // #84: vkGetQueryPoolResults with queryCount == 0 succeeds as a spec no-op without calling host driver.
    {
        qiv::gfx::VulkanWireDecoder dec(make_svc());
        uint64_t seq = 1ULL;
        std::optional<qiv::gfx::VkWireReader> rr;
        uint64_t qp_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(VK_QUERY_TYPE_TIMESTAMP));
            REQUIRE(w.write_pod<uint32_t>(4u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateQueryPool, seq++), rr).vk_result == VK_SUCCESS);
            REQUIRE(rr->read_pod(qp_id));
        }
        const uint32_t before = s_qp_get_calls.load(std::memory_order_acquire);
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint64_t>(qp_id));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(0u)); // queryCount == 0
            REQUIRE(w.write_pod<uint64_t>(16ULL));
            REQUIRE(w.write_pod<uint64_t>(8ULL));
            REQUIRE(w.write_pod<uint32_t>(VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkGetQueryPoolResults, seq++), rr).vk_result ==
                    VK_SUCCESS);
            std::span<const uint8_t> bytes;
            REQUIRE(rr->read_bytes(bytes));
            REQUIRE(bytes.size() == 16u);
        }
        REQUIRE(s_qp_get_calls.load(std::memory_order_acquire) == before);
        dec.destroy_all();
    }

    // #85: Graphics pipeline created for subpass 1 fails draw in subpass 0 (02685), succeeds in subpass 1.
    {
        qiv::gfx::VulkanWireDecoder dec(make_svc());
        uint64_t seq = 1ULL;
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto fx = w2_setup_draw_state_fixture(dec, seq);
        uint64_t rp2_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_array<qiv::gfx::vk_wire::WireAttachmentDescription>(nullptr, 0u));
            REQUIRE(w.write_pod<uint32_t>(2u));
            for (int sp = 0; sp < 2; ++sp) {
                REQUIRE(w.write_pod<uint32_t>(0u));
                REQUIRE(w.write_pod<uint32_t>(VK_PIPELINE_BIND_POINT_GRAPHICS));
                REQUIRE(w.write_array<qiv::gfx::vk_wire::WireAttachmentRef>(nullptr, 0u));
                REQUIRE(w.write_array<qiv::gfx::vk_wire::WireAttachmentRef>(nullptr, 0u));
                REQUIRE(w.write_array<qiv::gfx::vk_wire::WireAttachmentRef>(nullptr, 0u));
                REQUIRE(w.write_pod<uint32_t>(0u));
                REQUIRE(w.write_pod(qiv::gfx::vk_wire::WireAttachmentRef{VK_ATTACHMENT_UNUSED, 0u}));
                REQUIRE(w.write_array<uint32_t>(nullptr, 0u));
            }
            REQUIRE(w.write_array<qiv::gfx::vk_wire::WireSubpassDependency>(nullptr, 0u));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateRenderPass, seq++), rr).vk_result == VK_SUCCESS);
            REQUIRE(rr->read_pod(rp2_id));
        }
        uint64_t fb2_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint64_t>(rp2_id));
            REQUIRE(w.write_pod<uint32_t>(64u));
            REQUIRE(w.write_pod<uint32_t>(64u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_array<uint64_t>(nullptr, 0u));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateFramebuffer, seq++), rr).vk_result == VK_SUCCESS);
            REQUIRE(rr->read_pod(fb2_id));
        }
        const uint64_t pipe_sp1 =
            w2_create_graphics_pipe(dec, seq, fx.vs_id, fx.fs_id, fx.pl_id, rp2_id, {}, {}, /*subpass=*/1u);

        VkRenderPassBeginInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        bi.renderPass = reinterpret_cast<VkRenderPass>(static_cast<uintptr_t>(rp2_id));
        bi.framebuffer = reinterpret_cast<VkFramebuffer>(static_cast<uintptr_t>(fb2_id));
        bi.renderArea = {{0, 0}, {64u, 64u}};

        // Valid: draw with subpass-1 pipeline in subpass 1.
        {
            qiv::vk::QivVkCmdRecorder rec;
            REQUIRE(rec.begin(0u, nullptr));
            rec.cmd_begin_render_pass(&bi, VK_SUBPASS_CONTENTS_INLINE);
            rec.cmd_next_subpass(VK_SUBPASS_CONTENTS_INLINE);
            rec.cmd_bind_pipeline(
                VK_PIPELINE_BIND_POINT_GRAPHICS,
                reinterpret_cast<VkPipeline>(static_cast<uintptr_t>(pipe_sp1)));
            rec.cmd_draw(3u, 1u, 0u, 0u);
            rec.cmd_end_render_pass();
            REQUIRE(rec.end());
            REQUIRE(w2_dispatch(dec, rec.build_blob_packet(fx.cb_id, seq++), rr).vk_result == VK_SUCCESS);
        }
        // Invalid: draw with subpass-1 pipeline in subpass 0.
        {
            qiv::vk::QivVkCmdRecorder rec;
            REQUIRE(rec.begin(0u, nullptr));
            rec.cmd_begin_render_pass(&bi, VK_SUBPASS_CONTENTS_INLINE);
            rec.cmd_bind_pipeline(
                VK_PIPELINE_BIND_POINT_GRAPHICS,
                reinterpret_cast<VkPipeline>(static_cast<uintptr_t>(pipe_sp1)));
            rec.cmd_draw(3u, 1u, 0u, 0u);
            rec.cmd_next_subpass(VK_SUBPASS_CONTENTS_INLINE);
            rec.cmd_end_render_pass();
            REQUIRE(rec.end());
            REQUIRE(w2_dispatch(dec, rec.build_blob_packet(fx.cb_id, seq++), rr).vk_result ==
                    VK_ERROR_INITIALIZATION_FAILED);
        }
        dec.destroy_all();
    }

    // #86: vkCmdSetEvent2 with non-zero dependencyFlags rejected (VUID-vkCmdSetEvent2-dependencyFlags-03825).
    {
        qiv::gfx::VulkanWireDecoder dec(make_svc());
        uint64_t seq = 1ULL;
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto fx = w2_setup_draw_state_fixture(dec, seq);
        uint64_t ev_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateEvent, seq++), rr).vk_result == VK_SUCCESS);
            REQUIRE(rr->read_pod(ev_id));
        }
        const auto ev_h = reinterpret_cast<VkEvent>(static_cast<uintptr_t>(ev_id));
        // Valid: dependencyFlags == 0.
        {
            VkDependencyInfo dep{};
            dep.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
            dep.dependencyFlags = 0u;
            qiv::vk::QivVkCmdRecorder rec;
            REQUIRE(rec.begin(0u, nullptr));
            rec.cmd_set_event2(ev_h, &dep);
            REQUIRE(rec.end());
            REQUIRE(w2_dispatch(dec, rec.build_blob_packet(fx.cb_id, seq++), rr).vk_result == VK_SUCCESS);
        }
        // Invalid: dependencyFlags == VK_DEPENDENCY_BY_REGION_BIT.
        const uint32_t before = s_set_ev2_calls.load(std::memory_order_acquire);
        {
            VkDependencyInfo dep{};
            dep.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
            dep.dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT;
            qiv::vk::QivVkCmdRecorder rec;
            REQUIRE(rec.begin(0u, nullptr));
            rec.cmd_set_event2(ev_h, &dep);
            REQUIRE(rec.end());
            REQUIRE(w2_dispatch(dec, rec.build_blob_packet(fx.cb_id, seq++), rr).vk_result ==
                    VK_ERROR_INITIALIZATION_FAILED);
        }
        REQUIRE(s_set_ev2_calls.load(std::memory_order_acquire) == before);
        dec.destroy_all();
    }

    // #87: RenderPass compatibility includes pDependencies (VUID-VkRenderPassBeginInfo-renderPass-00904).
    {
        qiv::gfx::VulkanWireDecoder dec(make_svc());
        uint64_t seq = 1ULL;
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto fx = w2_setup_draw_state_fixture(dec, seq);
        auto make_dep_rp = [&](uint32_t src_access) {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_array<qiv::gfx::vk_wire::WireAttachmentDescription>(nullptr, 0u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(VK_PIPELINE_BIND_POINT_GRAPHICS));
            REQUIRE(w.write_array<qiv::gfx::vk_wire::WireAttachmentRef>(nullptr, 0u));
            REQUIRE(w.write_array<qiv::gfx::vk_wire::WireAttachmentRef>(nullptr, 0u));
            REQUIRE(w.write_array<qiv::gfx::vk_wire::WireAttachmentRef>(nullptr, 0u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod(qiv::gfx::vk_wire::WireAttachmentRef{VK_ATTACHMENT_UNUSED, 0u}));
            REQUIRE(w.write_array<uint32_t>(nullptr, 0u));
            const qiv::gfx::vk_wire::WireSubpassDependency dep{
                .src_subpass = VK_SUBPASS_EXTERNAL,
                .dst_subpass = 0u,
                .src_stage_mask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                .dst_stage_mask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                .src_access_mask = src_access,
                .dst_access_mask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                .dependency_flags = 0u,
            };
            REQUIRE(w.write_array(&dep, 1u));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateRenderPass, seq++), rr).vk_result == VK_SUCCESS);
            uint64_t id = 0ULL;
            REQUIRE(rr->read_pod(id));
            return id;
        };
        const uint64_t rp_a = make_dep_rp(VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
        const uint64_t rp_b = make_dep_rp(VK_ACCESS_MEMORY_WRITE_BIT);
        uint64_t fb_a = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint64_t>(rp_a));
            REQUIRE(w.write_pod<uint32_t>(64u));
            REQUIRE(w.write_pod<uint32_t>(64u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_array<uint64_t>(nullptr, 0u));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateFramebuffer, seq++), rr).vk_result == VK_SUCCESS);
            REQUIRE(rr->read_pod(fb_a));
        }
        VkRenderPassBeginInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        bi.renderPass = reinterpret_cast<VkRenderPass>(static_cast<uintptr_t>(rp_b));
        bi.framebuffer = reinterpret_cast<VkFramebuffer>(static_cast<uintptr_t>(fb_a));
        bi.renderArea = {{0, 0}, {64u, 64u}};
        qiv::vk::QivVkCmdRecorder rec;
        REQUIRE(rec.begin(0u, nullptr));
        rec.cmd_begin_render_pass(&bi, VK_SUBPASS_CONTENTS_INLINE);
        rec.cmd_end_render_pass();
        REQUIRE(rec.end());
        REQUIRE(w2_dispatch(dec, rec.build_blob_packet(fx.cb_id, seq++), rr).vk_result ==
                VK_ERROR_INITIALIZATION_FAILED);
        dec.destroy_all();
    }

    // #88: Un-reset query rejected by vkGetQueryPoolResults (no WAIT_BIT, 09401) and by vkCmdWriteTimestamp submit (00807).
    {
        qiv::gfx::VulkanWireDecoder dec(make_svc());
        uint64_t seq = 1ULL;
        std::optional<qiv::gfx::VkWireReader> rr;
        uint64_t qp_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(VK_QUERY_TYPE_TIMESTAMP));
            REQUIRE(w.write_pod<uint32_t>(2u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateQueryPool, seq++), rr).vk_result == VK_SUCCESS);
            REQUIRE(rr->read_pod(qp_id));
        }
        const uint32_t before = s_qp_get_calls.load(std::memory_order_acquire);
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint64_t>(qp_id));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint64_t>(8ULL));
            REQUIRE(w.write_pod<uint64_t>(8ULL));
            REQUIRE(w.write_pod<uint32_t>(VK_QUERY_RESULT_64_BIT)); // no WAIT_BIT, still un-reset!
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkGetQueryPoolResults, seq++), rr).vk_result ==
                    VK_ERROR_INITIALIZATION_FAILED);
        }
        REQUIRE(s_qp_get_calls.load(std::memory_order_acquire) == before);
        dec.destroy_all();
    }
    {
        qiv::gfx::VulkanWireDecoder dec(make_svc());
        uint64_t seq = 1ULL;
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto fx = w2_setup_draw_state_fixture(dec, seq);
        uint64_t qp_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(VK_QUERY_TYPE_TIMESTAMP));
            REQUIRE(w.write_pod<uint32_t>(2u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateQueryPool, seq++), rr).vk_result == VK_SUCCESS);
            REQUIRE(rr->read_pod(qp_id));
        }
        qiv::vk::QivVkCmdRecorder rec;
        REQUIRE(rec.begin(0u, nullptr));
        rec.cmd_write_timestamp(
            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
            reinterpret_cast<VkQueryPool>(static_cast<uintptr_t>(qp_id)),
            0u); // missing cmd_reset_query_pool!
        REQUIRE(rec.end());
        REQUIRE(w2_dispatch(dec, rec.build_blob_packet(fx.cb_id, seq++), rr).vk_result == VK_SUCCESS);
        qiv::gfx::VkWireWriter sw;
        REQUIRE(sw.write_pod<uint32_t>(1u));
        REQUIRE(sw.write_pod<uint64_t>(0ULL));
        REQUIRE(sw.write_pod<uint64_t>(0ULL));
        REQUIRE(sw.write_pod<uint64_t>(0ULL));
        const std::array<uint64_t, 1> cbs = {fx.cb_id};
        REQUIRE(sw.write_array<uint64_t>(cbs));
        REQUIRE(sw.write_pod<uint64_t>(0ULL));
        REQUIRE(sw.write_pod<uint8_t>(0u));
        REQUIRE(w2_dispatch(dec, sw.finish_packet(QIV_VK_OP_vkQueueSubmit, seq++), rr).vk_result ==
                VK_ERROR_INITIALIZATION_FAILED);
        dec.destroy_all();
    }

    // #89: blendEnable == VK_TRUE on a color format without COLOR_ATTACHMENT_BLEND_BIT rejected (06062 / 06053).
    {
        mock_vk.vkGetPhysicalDeviceFormatProperties =
            [](VkPhysicalDevice, VkFormat fmt, VkFormatProperties* props) {
                props->linearTilingFeatures = VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT;
                props->optimalTilingFeatures =
                    (fmt == VK_FORMAT_R32_UINT)
                        ? VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT
                        : (VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT);
                props->bufferFeatures = VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT;
            };
        qiv::gfx::VulkanWireDecoder dec(make_svc());
        uint64_t seq = 1ULL;
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto fx = w2_setup_draw_state_fixture(dec, seq);
        uint64_t rp_u32 = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            const qiv::gfx::vk_wire::WireAttachmentDescription att{
                .flags = 0u,
                .format = VK_FORMAT_R32_UINT,
                .samples = VK_SAMPLE_COUNT_1_BIT,
                .load_op = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                .store_op = VK_ATTACHMENT_STORE_OP_DONT_CARE,
                .stencil_load_op = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                .stencil_store_op = VK_ATTACHMENT_STORE_OP_DONT_CARE,
                .initial_layout = VK_IMAGE_LAYOUT_UNDEFINED,
                .final_layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            };
            REQUIRE(w.write_array(&att, 1u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(VK_PIPELINE_BIND_POINT_GRAPHICS));
            REQUIRE(w.write_array<qiv::gfx::vk_wire::WireAttachmentRef>(nullptr, 0u));
            const qiv::gfx::vk_wire::WireAttachmentRef col{0u, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
            REQUIRE(w.write_array(&col, 1u));
            REQUIRE(w.write_array<qiv::gfx::vk_wire::WireAttachmentRef>(nullptr, 0u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod(qiv::gfx::vk_wire::WireAttachmentRef{VK_ATTACHMENT_UNUSED, 0u}));
            REQUIRE(w.write_array<uint32_t>(nullptr, 0u));
            REQUIRE(w.write_array<qiv::gfx::vk_wire::WireSubpassDependency>(nullptr, 0u));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateRenderPass, seq++), rr).vk_result == VK_SUCCESS);
            REQUIRE(rr->read_pod(rp_u32));
        }
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        REQUIRE(w.write_pod<uint32_t>(1u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(2u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(VK_SHADER_STAGE_VERTEX_BIT));
        REQUIRE(w.write_pod<uint64_t>(fx.vs_id));
        REQUIRE(w.write_string("main"));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(VK_SHADER_STAGE_FRAGMENT_BIT));
        REQUIRE(w.write_pod<uint64_t>(fx.fs_id));
        REQUIRE(w.write_string("main"));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint8_t>(1u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_array<qiv::gfx::vk_wire::WireVertexInputBinding>(nullptr, 0u));
        REQUIRE(w.write_array<qiv::gfx::vk_wire::WireVertexInputAttribute>(nullptr, 0u));
        REQUIRE(w.write_pod<uint8_t>(1u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint8_t>(0u));
        REQUIRE(w.write_pod<uint8_t>(1u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(1u));
        const qiv::gfx::vk_wire::WireViewport vp{0.0f, 0.0f, 64.0f, 64.0f, 0.0f, 1.0f};
        REQUIRE(w.write_array(&vp, 1u));
        REQUIRE(w.write_pod<uint32_t>(1u));
        const qiv::gfx::vk_wire::WireRect2D sc{0, 0, 64u, 64u};
        REQUIRE(w.write_array(&sc, 1u));
        REQUIRE(w.write_pod<uint8_t>(1u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(VK_POLYGON_MODE_FILL));
        REQUIRE(w.write_pod<uint32_t>(VK_CULL_MODE_NONE));
        REQUIRE(w.write_pod<uint32_t>(VK_FRONT_FACE_COUNTER_CLOCKWISE));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<float>(0.0f));
        REQUIRE(w.write_pod<float>(0.0f));
        REQUIRE(w.write_pod<float>(0.0f));
        REQUIRE(w.write_pod<float>(1.0f));
        REQUIRE(w.write_pod<uint8_t>(1u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(VK_SAMPLE_COUNT_1_BIT));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<float>(0.0f));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_array<uint32_t>(nullptr, 0u));
        REQUIRE(w.write_pod<uint8_t>(0u)); // depthStencil absent
        REQUIRE(w.write_pod<uint8_t>(1u)); // colorBlend present
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(VK_LOGIC_OP_COPY));
        for (int k = 0; k < 4; ++k) {
            REQUIRE(w.write_pod<float>(0.0f));
        }
        const qiv::gfx::vk_wire::WireColorBlendAttachment cba{
            .blend_enable = 1u,
            .src_color = VK_BLEND_FACTOR_ONE,
            .dst_color = VK_BLEND_FACTOR_ZERO,
            .color_op = VK_BLEND_OP_ADD,
            .src_alpha = VK_BLEND_FACTOR_ONE,
            .dst_alpha = VK_BLEND_FACTOR_ZERO,
            .alpha_op = VK_BLEND_OP_ADD,
            .color_write_mask = 0xFu,
        };
        REQUIRE(w.write_array(&cba, 1u));
        REQUIRE(w.write_pod<uint8_t>(0u)); // dynamicState absent
        REQUIRE(w.write_pod<uint64_t>(fx.pl_id));
        REQUIRE(w.write_pod<uint64_t>(rp_u32));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        REQUIRE(w.write_pod<int32_t>(-1));
        REQUIRE(w.write_pod<uint8_t>(0u));
        REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateGraphicsPipelines, seq++), rr).vk_result ==
                VK_ERROR_INITIALIZATION_FAILED);
        dec.destroy_all();
    }

    // #90: Dynamic rendering graphics pipeline rejects fragment shader with OpCapability InputAttachment (06061).
    {
        qiv::gfx::VulkanWireDecoder dec(make_svc());
        uint64_t seq = 1ULL;
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto fx = w2_setup_draw_state_fixture(dec, seq);
        std::vector<uint32_t> spv_fs_inatt = {
            0x07230203u, 0x00010000u, 0x00000000u, 5u, 0u,
            (2u << 16u) | 17u, 1u,  // OpCapability Shader
            (2u << 16u) | 17u, 40u, // OpCapability InputAttachment
            (3u << 16u) | 14u, 0u, 1u,
            (5u << 16u) | 15u, 4u, 4u, 0x6E69616Du, 0x00000000u,
            (3u << 16u) | 16u, 4u, 7u,
            (2u << 16u) | 19u, 1u,
            (3u << 16u) | 33u, 2u, 1u,
            (5u << 16u) | 54u, 1u, 4u, 0u, 2u,
            (2u << 16u) | 248u, 3u,
            (1u << 16u) | 253u,
            (1u << 16u) | 56u,
        };
        const uint64_t fs_inatt = w2_create_shader_mod(dec, seq, spv_fs_inatt);
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        REQUIRE(w.write_pod<uint32_t>(1u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(2u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(VK_SHADER_STAGE_VERTEX_BIT));
        REQUIRE(w.write_pod<uint64_t>(fx.vs_id));
        REQUIRE(w.write_string("main"));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(VK_SHADER_STAGE_FRAGMENT_BIT));
        REQUIRE(w.write_pod<uint64_t>(fs_inatt));
        REQUIRE(w.write_string("main"));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint8_t>(1u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_array<qiv::gfx::vk_wire::WireVertexInputBinding>(nullptr, 0u));
        REQUIRE(w.write_array<qiv::gfx::vk_wire::WireVertexInputAttribute>(nullptr, 0u));
        REQUIRE(w.write_pod<uint8_t>(1u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint8_t>(0u));
        REQUIRE(w.write_pod<uint8_t>(1u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(1u));
        const qiv::gfx::vk_wire::WireViewport vp{0.0f, 0.0f, 64.0f, 64.0f, 0.0f, 1.0f};
        REQUIRE(w.write_array(&vp, 1u));
        REQUIRE(w.write_pod<uint32_t>(1u));
        const qiv::gfx::vk_wire::WireRect2D sc{0, 0, 64u, 64u};
        REQUIRE(w.write_array(&sc, 1u));
        REQUIRE(w.write_pod<uint8_t>(1u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(VK_POLYGON_MODE_FILL));
        REQUIRE(w.write_pod<uint32_t>(VK_CULL_MODE_NONE));
        REQUIRE(w.write_pod<uint32_t>(VK_FRONT_FACE_COUNTER_CLOCKWISE));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<float>(0.0f));
        REQUIRE(w.write_pod<float>(0.0f));
        REQUIRE(w.write_pod<float>(0.0f));
        REQUIRE(w.write_pod<float>(1.0f));
        REQUIRE(w.write_pod<uint8_t>(1u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(VK_SAMPLE_COUNT_1_BIT));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<float>(0.0f));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_array<uint32_t>(nullptr, 0u));
        REQUIRE(w.write_pod<uint8_t>(0u));
        REQUIRE(w.write_pod<uint8_t>(0u));
        REQUIRE(w.write_pod<uint8_t>(0u));
        REQUIRE(w.write_pod<uint64_t>(fx.pl_id));
        REQUIRE(w.write_pod<uint64_t>(0ULL)); // renderPass = VK_NULL_HANDLE (dynamic rendering)
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        REQUIRE(w.write_pod<int32_t>(-1));
        REQUIRE(w.write_pod<uint8_t>(1u)); // has_ren_info = true
        REQUIRE(w.write_pod<uint32_t>(0u)); // viewMask
        REQUIRE(w.write_array<uint32_t>(nullptr, 0u));
        REQUIRE(w.write_pod<uint32_t>(VK_FORMAT_UNDEFINED));
        REQUIRE(w.write_pod<uint32_t>(VK_FORMAT_UNDEFINED));
        REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateGraphicsPipelines, seq++), rr).vk_result ==
                VK_ERROR_INITIALIZATION_FAILED);
        dec.destroy_all();
    }

    // #91: VK_PIPELINE_STAGE_2_CLEAR_BIT permits TRANSFER_WRITE_BIT but rejects TRANSFER_READ_BIT (03914).
    {
        qiv::gfx::VulkanWireDecoder dec(make_svc());
        uint64_t seq = 1ULL;
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto fx = w2_setup_draw_state_fixture(dec, seq);
        const auto vbuf_h = reinterpret_cast<VkBuffer>(static_cast<uintptr_t>(fx.vbuf_id));
        // Valid: CLEAR_BIT + TRANSFER_WRITE_BIT
        {
            VkBufferMemoryBarrier2 bmb{};
            bmb.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2;
            bmb.srcStageMask = VK_PIPELINE_STAGE_2_CLEAR_BIT;
            bmb.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
            bmb.dstStageMask = VK_PIPELINE_STAGE_2_CLEAR_BIT;
            bmb.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
            bmb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            bmb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            bmb.buffer = vbuf_h;
            bmb.offset = 0ULL;
            bmb.size = 64ULL;
            VkDependencyInfo dep{};
            dep.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
            dep.bufferMemoryBarrierCount = 1u;
            dep.pBufferMemoryBarriers = &bmb;
            qiv::vk::QivVkCmdRecorder rec;
            REQUIRE(rec.begin(0u, nullptr));
            rec.cmd_pipeline_barrier2(&dep);
            REQUIRE(rec.end());
            REQUIRE(w2_dispatch(dec, rec.build_blob_packet(fx.cb_id, seq++), rr).vk_result == VK_SUCCESS);
        }
        // Invalid: CLEAR_BIT + TRANSFER_READ_BIT
        const uint32_t before = s_bar2_calls.load(std::memory_order_acquire);
        {
            VkBufferMemoryBarrier2 bmb{};
            bmb.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2;
            bmb.srcStageMask = VK_PIPELINE_STAGE_2_CLEAR_BIT;
            bmb.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
            bmb.dstStageMask = VK_PIPELINE_STAGE_2_CLEAR_BIT;
            bmb.dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
            bmb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            bmb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            bmb.buffer = vbuf_h;
            bmb.offset = 0ULL;
            bmb.size = 64ULL;
            VkDependencyInfo dep{};
            dep.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
            dep.bufferMemoryBarrierCount = 1u;
            dep.pBufferMemoryBarriers = &bmb;
            qiv::vk::QivVkCmdRecorder rec;
            REQUIRE(rec.begin(0u, nullptr));
            rec.cmd_pipeline_barrier2(&dep);
            REQUIRE(rec.end());
            REQUIRE(w2_dispatch(dec, rec.build_blob_packet(fx.cb_id, seq++), rr).vk_result ==
                    VK_ERROR_INITIALIZATION_FAILED);
        }
        REQUIRE(s_bar2_calls.load(std::memory_order_acquire) == before);
        dec.destroy_all();
    }

    // #92: Dynamic rendering draw with VK_NULL_HANDLE color attachment rejects non-UNDEFINED pipeline format (08912).
    {
        qiv::gfx::VulkanWireDecoder dec(make_svc());
        uint64_t seq = 1ULL;
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto fx = w2_setup_draw_state_fixture(dec, seq);
        uint64_t dyn_pipe = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint64_t>(0ULL));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(2u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(VK_SHADER_STAGE_VERTEX_BIT));
            REQUIRE(w.write_pod<uint64_t>(fx.vs_id));
            REQUIRE(w.write_string("main"));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(VK_SHADER_STAGE_FRAGMENT_BIT));
            REQUIRE(w.write_pod<uint64_t>(fx.fs_id));
            REQUIRE(w.write_string("main"));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint8_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_array<qiv::gfx::vk_wire::WireVertexInputBinding>(nullptr, 0u));
            REQUIRE(w.write_array<qiv::gfx::vk_wire::WireVertexInputAttribute>(nullptr, 0u));
            REQUIRE(w.write_pod<uint8_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint8_t>(0u));
            REQUIRE(w.write_pod<uint8_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            const qiv::gfx::vk_wire::WireViewport vp{0.0f, 0.0f, 64.0f, 64.0f, 0.0f, 1.0f};
            REQUIRE(w.write_array(&vp, 1u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            const qiv::gfx::vk_wire::WireRect2D sc{0, 0, 64u, 64u};
            REQUIRE(w.write_array(&sc, 1u));
            REQUIRE(w.write_pod<uint8_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(VK_POLYGON_MODE_FILL));
            REQUIRE(w.write_pod<uint32_t>(VK_CULL_MODE_NONE));
            REQUIRE(w.write_pod<uint32_t>(VK_FRONT_FACE_COUNTER_CLOCKWISE));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<float>(0.0f));
            REQUIRE(w.write_pod<float>(0.0f));
            REQUIRE(w.write_pod<float>(0.0f));
            REQUIRE(w.write_pod<float>(1.0f));
            REQUIRE(w.write_pod<uint8_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(VK_SAMPLE_COUNT_1_BIT));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<float>(0.0f));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_array<uint32_t>(nullptr, 0u));
            REQUIRE(w.write_pod<uint8_t>(0u));
            REQUIRE(w.write_pod<uint8_t>(1u)); // colorBlend present for 1 color attachment
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(VK_LOGIC_OP_COPY));
            for (int k = 0; k < 4; ++k) {
                REQUIRE(w.write_pod<float>(0.0f));
            }
            const qiv::gfx::vk_wire::WireColorBlendAttachment cba{
                .blend_enable = 0u,
                .src_color = VK_BLEND_FACTOR_ONE,
                .dst_color = VK_BLEND_FACTOR_ZERO,
                .color_op = VK_BLEND_OP_ADD,
                .src_alpha = VK_BLEND_FACTOR_ONE,
                .dst_alpha = VK_BLEND_FACTOR_ZERO,
                .alpha_op = VK_BLEND_OP_ADD,
                .color_write_mask = 0xFu,
            };
            REQUIRE(w.write_array(&cba, 1u));
            REQUIRE(w.write_pod<uint8_t>(0u));
            REQUIRE(w.write_pod<uint64_t>(fx.pl_id));
            REQUIRE(w.write_pod<uint64_t>(0ULL));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint64_t>(0ULL));
            REQUIRE(w.write_pod<int32_t>(-1));
            REQUIRE(w.write_pod<uint8_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            const uint32_t cfmt = VK_FORMAT_R8G8B8A8_UNORM;
            REQUIRE(w.write_array(&cfmt, 1u));
            REQUIRE(w.write_pod<uint32_t>(VK_FORMAT_UNDEFINED));
            REQUIRE(w.write_pod<uint32_t>(VK_FORMAT_UNDEFINED));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateGraphicsPipelines, seq++), rr).vk_result ==
                    VK_SUCCESS);
            const auto ids = rr->read_array<uint64_t>(4u);
            REQUIRE(ids.has_value());
            dyn_pipe = (*ids)[0];
        }
        VkRenderingAttachmentInfo null_color{};
        null_color.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        null_color.imageView = VK_NULL_HANDLE;
        null_color.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        null_color.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        null_color.storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        VkRenderingInfo ri{};
        ri.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
        ri.renderArea = {{0, 0}, {64u, 64u}};
        ri.layerCount = 1u;
        ri.colorAttachmentCount = 1u;
        ri.pColorAttachments = &null_color;
        qiv::vk::QivVkCmdRecorder rec;
        REQUIRE(rec.begin(0u, nullptr));
        rec.cmd_begin_rendering(&ri);
        rec.cmd_bind_pipeline(
            VK_PIPELINE_BIND_POINT_GRAPHICS,
            reinterpret_cast<VkPipeline>(static_cast<uintptr_t>(dyn_pipe)));
        rec.cmd_draw(3u, 1u, 0u, 0u);
        rec.cmd_end_rendering();
        REQUIRE(rec.end());
        REQUIRE(w2_dispatch(dec, rec.build_blob_packet(fx.cb_id, seq++), rr).vk_result ==
                VK_ERROR_INITIALIZATION_FAILED);
        dec.destroy_all();
    }

    // #93: Host vkSetEvent drains in-flight GPU work referencing the event (VUID-vkSetEvent-event-09543).
    {
        std::atomic<bool> gate_open{false};
        std::atomic<uint64_t> next_serial{1ULL};
        qiv::gfx::VulkanSyncThread sync_thread(
            [&](uint64_t, uint64_t) -> int32_t {
                return gate_open.load(std::memory_order_acquire) ? VK_SUCCESS : VK_TIMEOUT;
            },
            [&](uint64_t) { live_handles.fetch_sub(1u, std::memory_order_relaxed); });
        auto svc = make_svc();
        svc.sync_thread = &sync_thread;
        svc.next_sync_serial = &next_serial;
        qiv::gfx::VulkanWireDecoder dec(svc);
        uint64_t seq = 1ULL;
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto fx = w2_setup_draw_state_fixture(dec, seq);
        uint64_t ev_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateEvent, seq++), rr).vk_result == VK_SUCCESS);
            REQUIRE(rr->read_pod(ev_id));
        }
        {
            VkDependencyInfo dep{};
            dep.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
            qiv::vk::QivVkCmdRecorder rec;
            REQUIRE(rec.begin(0u, nullptr));
            rec.cmd_set_event2(reinterpret_cast<VkEvent>(static_cast<uintptr_t>(ev_id)), &dep);
            REQUIRE(rec.end());
            REQUIRE(w2_dispatch(dec, rec.build_blob_packet(fx.cb_id, seq++), rr).vk_result == VK_SUCCESS);
        }
        {
            qiv::gfx::VkWireWriter sw;
            REQUIRE(sw.write_pod<uint32_t>(1u));
            REQUIRE(sw.write_pod<uint64_t>(0ULL));
            REQUIRE(sw.write_pod<uint64_t>(0ULL));
            REQUIRE(sw.write_pod<uint64_t>(0ULL));
            const std::array<uint64_t, 1> cbs = {fx.cb_id};
            REQUIRE(sw.write_array<uint64_t>(cbs));
            REQUIRE(sw.write_pod<uint64_t>(0ULL));
            REQUIRE(sw.write_pod<uint8_t>(0u));
            REQUIRE(w2_dispatch(dec, sw.finish_packet(QIV_VK_OP_vkQueueSubmit, seq++), rr).vk_result == VK_SUCCESS);
        }
        const uint32_t before_set = s_host_set_ev_calls.load(std::memory_order_acquire);
        std::atomic<bool> set_done{false};
        int32_t set_res = VK_ERROR_UNKNOWN;
        std::thread releaser([&]() {
            std::this_thread::sleep_for(std::chrono::milliseconds(40));
            gate_open.store(true, std::memory_order_release);
        });
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint64_t>(ev_id));
            set_res = w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkSetEvent, seq++), rr).vk_result;
            set_done.store(true, std::memory_order_release);
        }
        releaser.join();
        REQUIRE(set_done.load(std::memory_order_acquire));
        REQUIRE(set_res == VK_SUCCESS);
        REQUIRE(gate_open.load(std::memory_order_acquire));
        REQUIRE(s_host_set_ev_calls.load(std::memory_order_acquire) == before_set + 1u);
        dec.destroy_all();
        sync_thread.stop();
    }

    // #94: vkCmdSetDeviceMask(1) inside an inherited secondary render pass is a no-op on single-device
    // logical devices and does not emit to the host (VUID-vkCmdSetDeviceMask-deviceMask-00111).
    {
        qiv::gfx::VulkanWireDecoder dec(make_svc());
        uint64_t seq = 1ULL;
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto fx = w2_setup_draw_state_fixture(dec, seq);
        VkCommandBufferInheritanceInfo inh{};
        inh.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO;
        inh.renderPass = reinterpret_cast<VkRenderPass>(static_cast<uintptr_t>(fx.rp_id));
        inh.subpass = 0u;
        inh.framebuffer = reinterpret_cast<VkFramebuffer>(static_cast<uintptr_t>(fx.fb_id));
        qiv::vk::QivVkCmdRecorder srec;
        REQUIRE(srec.begin(VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT, &inh));
        srec.cmd_set_device_mask(1u);
        REQUIRE(srec.end());
        const uint32_t before = s_dev_mask_calls.load(std::memory_order_acquire);
        REQUIRE(w2_dispatch(dec, srec.build_blob_packet(fx.sec_cb_id, seq++), rr).vk_result == VK_SUCCESS);
        REQUIRE(s_dev_mask_calls.load(std::memory_order_acquire) == before);
        dec.destroy_all();
    }

    // #95: vkCmdClearAttachments validates depthStencil.depth in [0.0, 1.0] even for STENCIL_BIT-only clears
    // (VUID-VkClearDepthStencilValue-depth-00022).
    {
        qiv::gfx::VulkanWireDecoder dec(make_svc());
        uint64_t seq = 1ULL;
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto fx = w2_setup_draw_state_fixture(dec, seq);
        VkRenderPassBeginInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        bi.renderPass = reinterpret_cast<VkRenderPass>(static_cast<uintptr_t>(fx.rp_id));
        bi.framebuffer = reinterpret_cast<VkFramebuffer>(static_cast<uintptr_t>(fx.fb_id));
        bi.renderArea = {{0, 0}, {64u, 64u}};
        VkClearAttachment bad_st{};
        bad_st.aspectMask = VK_IMAGE_ASPECT_STENCIL_BIT;
        bad_st.clearValue.depthStencil.depth = 51.2f;
        bad_st.clearValue.depthStencil.stencil = 0u;
        VkClearRect cr{{{0, 0}, {16u, 16u}}, 0u, 1u};
        qiv::vk::QivVkCmdRecorder rec;
        REQUIRE(rec.begin(0u, nullptr));
        rec.cmd_begin_render_pass(&bi, VK_SUBPASS_CONTENTS_INLINE);
        rec.cmd_clear_attachments(1u, &bad_st, 1u, &cr);
        rec.cmd_end_render_pass();
        REQUIRE(rec.end());
        REQUIRE(w2_dispatch(dec, rec.build_blob_packet(fx.cb_id, seq++), rr).vk_result ==
                VK_ERROR_INITIALIZATION_FAILED);
        dec.destroy_all();
    }

    // #96: vkCmdClearColorImage rejects 64-bit formats with > 2 components (VUID-vkCmdClearColorImage-image-09678).
    {
        mock_vk.vkGetPhysicalDeviceFormatProperties =
            [](VkPhysicalDevice, VkFormat, VkFormatProperties* props) {
                props->linearTilingFeatures = VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
                props->optimalTilingFeatures =
                    VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT |
                    VK_FORMAT_FEATURE_TRANSFER_DST_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
                props->bufferFeatures = VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT;
            };
        qiv::gfx::VulkanWireDecoder dec(make_svc());
        uint64_t seq = 1ULL;
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto fx = w2_setup_draw_state_fixture(dec, seq);
        uint64_t img64_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_TYPE_2D));
            REQUIRE(w.write_pod<uint32_t>(VK_FORMAT_R64G64B64A64_UINT));
            REQUIRE(w.write_pod<uint32_t>(16u));
            REQUIRE(w.write_pod<uint32_t>(16u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(VK_SAMPLE_COUNT_1_BIT));
            REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_TILING_OPTIMAL));
            REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_USAGE_TRANSFER_DST_BIT));
            REQUIRE(w.write_pod<uint32_t>(VK_SHARING_MODE_EXCLUSIVE));
            REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_LAYOUT_UNDEFINED));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateImage, seq++), rr).vk_result == VK_SUCCESS);
            REQUIRE(rr->read_pod(img64_id));
        }
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint64_t>(img64_id));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkGetImageMemoryRequirements, seq++), rr).vk_result ==
                    VK_SUCCESS);
        }
        uint64_t mem64_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint64_t>(8192ULL));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint64_t>(0ULL));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkAllocateMemory, seq++), rr).vk_result == VK_SUCCESS);
            REQUIRE(rr->read_pod(mem64_id));
        }
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint64_t>(img64_id));
            REQUIRE(w.write_pod<uint64_t>(mem64_id));
            REQUIRE(w.write_pod<uint64_t>(0ULL));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkBindImageMemory, seq++), rr).vk_result == VK_SUCCESS);
        }
        const VkImageSubresourceRange rng{VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
        const VkClearColorValue cv{{0.0f, 0.0f, 0.0f, 1.0f}};
        VkImageMemoryBarrier to_dst{};
        to_dst.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        to_dst.srcAccessMask = 0u;
        to_dst.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        to_dst.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        to_dst.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        to_dst.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        to_dst.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        to_dst.image = reinterpret_cast<VkImage>(static_cast<uintptr_t>(img64_id));
        to_dst.subresourceRange = rng;
        qiv::vk::QivVkCmdRecorder rec;
        REQUIRE(rec.begin(0u, nullptr));
        rec.cmd_pipeline_barrier(
            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0u,
            0u, nullptr, 0u, nullptr, 1u, &to_dst);
        rec.cmd_clear_color_image(
            reinterpret_cast<VkImage>(static_cast<uintptr_t>(img64_id)),
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cv, 1u, &rng);
        REQUIRE(rec.end());
        REQUIRE(w2_dispatch(dec, rec.build_blob_packet(fx.cb_id, seq++), rr).vk_result ==
                VK_ERROR_INITIALIZATION_FAILED);
        dec.destroy_all();
    }

    // #97: alphaToCoverageEnable == VK_TRUE without Location 0 Component 3 alpha output rejected (08891).
    {
        qiv::gfx::VulkanWireDecoder dec(make_svc());
        uint64_t seq = 1ULL;
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto fx = w2_setup_draw_state_fixture(dec, seq);
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        REQUIRE(w.write_pod<uint32_t>(1u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(2u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(VK_SHADER_STAGE_VERTEX_BIT));
        REQUIRE(w.write_pod<uint64_t>(fx.vs_id));
        REQUIRE(w.write_string("main"));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(VK_SHADER_STAGE_FRAGMENT_BIT));
        REQUIRE(w.write_pod<uint64_t>(fx.fs_id)); // minimal FS with no Location 0 output
        REQUIRE(w.write_string("main"));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint8_t>(1u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_array<qiv::gfx::vk_wire::WireVertexInputBinding>(nullptr, 0u));
        REQUIRE(w.write_array<qiv::gfx::vk_wire::WireVertexInputAttribute>(nullptr, 0u));
        REQUIRE(w.write_pod<uint8_t>(1u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint8_t>(0u));
        REQUIRE(w.write_pod<uint8_t>(1u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(1u));
        const qiv::gfx::vk_wire::WireViewport vp{0.0f, 0.0f, 64.0f, 64.0f, 0.0f, 1.0f};
        REQUIRE(w.write_array(&vp, 1u));
        REQUIRE(w.write_pod<uint32_t>(1u));
        const qiv::gfx::vk_wire::WireRect2D sc{0, 0, 64u, 64u};
        REQUIRE(w.write_array(&sc, 1u));
        REQUIRE(w.write_pod<uint8_t>(1u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(VK_POLYGON_MODE_FILL));
        REQUIRE(w.write_pod<uint32_t>(VK_CULL_MODE_NONE));
        REQUIRE(w.write_pod<uint32_t>(VK_FRONT_FACE_COUNTER_CLOCKWISE));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<float>(0.0f));
        REQUIRE(w.write_pod<float>(0.0f));
        REQUIRE(w.write_pod<float>(0.0f));
        REQUIRE(w.write_pod<float>(1.0f));
        REQUIRE(w.write_pod<uint8_t>(1u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(VK_SAMPLE_COUNT_1_BIT));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<float>(0.0f));
        REQUIRE(w.write_pod<uint32_t>(1u)); // alphaToCoverageEnable = VK_TRUE
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_array<uint32_t>(nullptr, 0u));
        REQUIRE(w.write_pod<uint8_t>(0u));
        REQUIRE(w.write_pod<uint8_t>(0u));
        REQUIRE(w.write_pod<uint8_t>(0u));
        REQUIRE(w.write_pod<uint64_t>(fx.pl_id));
        REQUIRE(w.write_pod<uint64_t>(fx.rp_id));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        REQUIRE(w.write_pod<int32_t>(-1));
        REQUIRE(w.write_pod<uint8_t>(0u));
        REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateGraphicsPipelines, seq++), rr).vk_result ==
                VK_ERROR_INITIALIZATION_FAILED);
        dec.destroy_all();
    }

    // #98: vkCmdCopyQueryPoolResults rejects dstOffset + queryCount * stride > dstBuffer->size (00824).
    {
        qiv::gfx::VulkanWireDecoder dec(make_svc());
        uint64_t seq = 1ULL;
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto fx = w2_setup_draw_state_fixture(dec, seq);
        uint64_t qp_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(VK_QUERY_TYPE_TIMESTAMP));
            REQUIRE(w.write_pod<uint32_t>(4u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateQueryPool, seq++), rr).vk_result == VK_SUCCESS);
            REQUIRE(rr->read_pod(qp_id));
        }
        const uint64_t buf_id = w2_create_bound_buffer(dec, seq, 256ULL);
        // queryCount=2, stride=240 -> (2-1)*240+8=248 <= 256, but 2*240=480 > 256 -> must fail!
        qiv::vk::QivVkCmdRecorder rec;
        REQUIRE(rec.begin(0u, nullptr));
        rec.cmd_copy_query_pool_results(
            reinterpret_cast<VkQueryPool>(static_cast<uintptr_t>(qp_id)),
            0u, 2u, reinterpret_cast<VkBuffer>(static_cast<uintptr_t>(buf_id)),
            0ULL, 240ULL, VK_QUERY_RESULT_64_BIT);
        REQUIRE(rec.end());
        REQUIRE(w2_dispatch(dec, rec.build_blob_packet(fx.cb_id, seq++), rr).vk_result ==
                VK_ERROR_INITIALIZATION_FAILED);
        dec.destroy_all();
    }

    // #99: vkCmdEndRenderPass on a secondary CB with RENDER_PASS_CONTINUE_BIT rejected (bufferlevel).
    {
        qiv::gfx::VulkanWireDecoder dec(make_svc());
        uint64_t seq = 1ULL;
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto fx = w2_setup_draw_state_fixture(dec, seq);
        VkCommandBufferInheritanceInfo inh{};
        inh.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO;
        inh.renderPass = reinterpret_cast<VkRenderPass>(static_cast<uintptr_t>(fx.rp_id));
        inh.subpass = 0u;
        inh.framebuffer = reinterpret_cast<VkFramebuffer>(static_cast<uintptr_t>(fx.fb_id));
        qiv::vk::QivVkCmdRecorder srec;
        REQUIRE(srec.begin(VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT, &inh));
        srec.cmd_end_render_pass();
        REQUIRE(srec.end());
        REQUIRE(w2_dispatch(dec, srec.build_blob_packet(fx.sec_cb_id, seq++), rr).vk_result ==
                VK_ERROR_INITIALIZATION_FAILED);
        dec.destroy_all();
    }

    // #100: Mutable image view format must belong to the same format compatibility class (01761).
    {
        mock_vk.vkGetPhysicalDeviceFormatProperties =
            [](VkPhysicalDevice, VkFormat, VkFormatProperties* props) {
                props->linearTilingFeatures = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
                props->optimalTilingFeatures =
                    VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT |
                    VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT;
                props->bufferFeatures = VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT;
            };
        // D16_UNORM image cannot be viewed as R8G8B8A8_UNORM or R16_UNORM even with MUTABLE_FORMAT_BIT.
        for (VkFormat bad_fmt : {VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R16_UNORM}) {
            qiv::gfx::VulkanWireDecoder dec(make_svc());
            uint64_t seq = 1ULL;
            std::optional<qiv::gfx::VkWireReader> rr;
            uint64_t d16_id = 0ULL;
            {
                qiv::gfx::VkWireWriter w;
                REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT));
                REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_TYPE_2D));
                REQUIRE(w.write_pod<uint32_t>(VK_FORMAT_D16_UNORM));
                REQUIRE(w.write_pod<uint32_t>(16u));
                REQUIRE(w.write_pod<uint32_t>(16u));
                REQUIRE(w.write_pod<uint32_t>(1u));
                REQUIRE(w.write_pod<uint32_t>(1u));
                REQUIRE(w.write_pod<uint32_t>(1u));
                REQUIRE(w.write_pod<uint32_t>(VK_SAMPLE_COUNT_1_BIT));
                REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_TILING_OPTIMAL));
                REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_USAGE_SAMPLED_BIT));
                REQUIRE(w.write_pod<uint32_t>(VK_SHARING_MODE_EXCLUSIVE));
                REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_LAYOUT_UNDEFINED));
                REQUIRE(w.write_pod<uint32_t>(0u));
                REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateImage, seq++), rr).vk_result == VK_SUCCESS);
                REQUIRE(rr->read_pod(d16_id));
            }
            {
                qiv::gfx::VkWireWriter w;
                REQUIRE(w.write_pod<uint64_t>(d16_id));
                REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkGetImageMemoryRequirements, seq++), rr).vk_result ==
                        VK_SUCCESS);
            }
            uint64_t mem_id = 0ULL;
            {
                qiv::gfx::VkWireWriter w;
                REQUIRE(w.write_pod<uint64_t>(8192ULL));
                REQUIRE(w.write_pod<uint32_t>(0u));
                REQUIRE(w.write_pod<uint32_t>(0u));
                REQUIRE(w.write_pod<uint64_t>(0ULL));
                REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkAllocateMemory, seq++), rr).vk_result ==
                        VK_SUCCESS);
                REQUIRE(rr->read_pod(mem_id));
            }
            {
                qiv::gfx::VkWireWriter w;
                REQUIRE(w.write_pod<uint64_t>(d16_id));
                REQUIRE(w.write_pod<uint64_t>(mem_id));
                REQUIRE(w.write_pod<uint64_t>(0ULL));
                REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkBindImageMemory, seq++), rr).vk_result ==
                        VK_SUCCESS);
            }
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint64_t>(d16_id));
            REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_VIEW_TYPE_2D));
            REQUIRE(w.write_pod<uint32_t>(bad_fmt));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_ASPECT_COLOR_BIT));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateImageView, seq++), rr).vk_result ==
                    VK_ERROR_INITIALIZATION_FAILED);
            dec.destroy_all();
        }
    }

    // #101: vkCmdPipelineBarrier inside a render pass requires a matching subpass self-dependency (07889).
    {
        qiv::gfx::VulkanWireDecoder dec(make_svc());
        uint64_t seq = 1ULL;
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto fx = w2_setup_draw_state_fixture(dec, seq); // rp_id has 0 dependencies
        VkRenderPassBeginInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        bi.renderPass = reinterpret_cast<VkRenderPass>(static_cast<uintptr_t>(fx.rp_id));
        bi.framebuffer = reinterpret_cast<VkFramebuffer>(static_cast<uintptr_t>(fx.fb_id));
        bi.renderArea = {{0, 0}, {64u, 64u}};
        qiv::vk::QivVkCmdRecorder rec;
        REQUIRE(rec.begin(0u, nullptr));
        rec.cmd_begin_render_pass(&bi, VK_SUBPASS_CONTENTS_INLINE);
        rec.cmd_pipeline_barrier(
            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
            VK_DEPENDENCY_BY_REGION_BIT,
            0u, nullptr, 0u, nullptr, 0u, nullptr);
        rec.cmd_end_render_pass();
        REQUIRE(rec.end());
        REQUIRE(w2_dispatch(dec, rec.build_blob_packet(fx.cb_id, seq++), rr).vk_result ==
                VK_ERROR_INITIALIZATION_FAILED);
        dec.destroy_all();
    }
    {
        // Positive: render pass WITH a matching self-dependency on subpass 0 accepts the barrier.
        qiv::gfx::VulkanWireDecoder dec(make_svc());
        uint64_t seq = 1ULL;
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto fx = w2_setup_draw_state_fixture(dec, seq);
        uint64_t rp_sd = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_array<qiv::gfx::vk_wire::WireAttachmentDescription>(nullptr, 0u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(VK_PIPELINE_BIND_POINT_GRAPHICS));
            REQUIRE(w.write_array<qiv::gfx::vk_wire::WireAttachmentRef>(nullptr, 0u));
            REQUIRE(w.write_array<qiv::gfx::vk_wire::WireAttachmentRef>(nullptr, 0u));
            REQUIRE(w.write_array<qiv::gfx::vk_wire::WireAttachmentRef>(nullptr, 0u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod(qiv::gfx::vk_wire::WireAttachmentRef{VK_ATTACHMENT_UNUSED, 0u}));
            REQUIRE(w.write_array<uint32_t>(nullptr, 0u));
            const qiv::gfx::vk_wire::WireSubpassDependency self_dep{
                .src_subpass = 0u,
                .dst_subpass = 0u,
                .src_stage_mask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                .dst_stage_mask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                .src_access_mask = 0u,
                .dst_access_mask = 0u,
                .dependency_flags = VK_DEPENDENCY_BY_REGION_BIT,
            };
            REQUIRE(w.write_array(&self_dep, 1u));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateRenderPass, seq++), rr).vk_result == VK_SUCCESS);
            REQUIRE(rr->read_pod(rp_sd));
        }
        uint64_t fb_sd = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint64_t>(rp_sd));
            REQUIRE(w.write_pod<uint32_t>(64u));
            REQUIRE(w.write_pod<uint32_t>(64u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_array<uint64_t>(nullptr, 0u));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateFramebuffer, seq++), rr).vk_result == VK_SUCCESS);
            REQUIRE(rr->read_pod(fb_sd));
        }
        VkRenderPassBeginInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        bi.renderPass = reinterpret_cast<VkRenderPass>(static_cast<uintptr_t>(rp_sd));
        bi.framebuffer = reinterpret_cast<VkFramebuffer>(static_cast<uintptr_t>(fb_sd));
        bi.renderArea = {{0, 0}, {64u, 64u}};
        qiv::vk::QivVkCmdRecorder rec;
        REQUIRE(rec.begin(0u, nullptr));
        rec.cmd_begin_render_pass(&bi, VK_SUBPASS_CONTENTS_INLINE);
        rec.cmd_pipeline_barrier(
            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
            VK_DEPENDENCY_BY_REGION_BIT,
            0u, nullptr, 0u, nullptr, 0u, nullptr);
        rec.cmd_end_render_pass();
        REQUIRE(rec.end());
        REQUIRE(w2_dispatch(dec, rec.build_blob_packet(fx.cb_id, seq++), rr).vk_result == VK_SUCCESS);
        dec.destroy_all();
    }

    // #102: Multiview render pass framebuffer attachments must have layerCount > highest bit in viewMask (04536).
    {
        auto svc = make_svc();
        svc.host_caps.vk11_feature_bits |= qiv::gfx::kVk11FeatMultiview;
        qiv::gfx::VulkanWireDecoder dec(svc);
        uint64_t seq = 1ULL;
        std::optional<qiv::gfx::VkWireReader> rr;
        const uint64_t img_1layer = w2_create_bound_image(dec, seq); // 1 array layer
        uint64_t iv_1layer = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint64_t>(img_1layer));
            REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_VIEW_TYPE_2D_ARRAY));
            REQUIRE(w.write_pod<uint32_t>(VK_FORMAT_R8G8B8A8_UNORM));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_ASPECT_COLOR_BIT));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateImageView, seq++), rr).vk_result == VK_SUCCESS);
            REQUIRE(rr->read_pod(iv_1layer));
        }
        uint64_t rp_mv = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            qiv::gfx::vk_wire::WireAttachmentDescription2 att{};
            att.format = VK_FORMAT_R8G8B8A8_UNORM;
            att.samples = VK_SAMPLE_COUNT_1_BIT;
            att.load_op = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
            att.store_op = VK_ATTACHMENT_STORE_OP_DONT_CARE;
            att.stencil_load_op = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
            att.stencil_store_op = VK_ATTACHMENT_STORE_OP_DONT_CARE;
            att.initial_layout = VK_IMAGE_LAYOUT_UNDEFINED;
            att.final_layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            REQUIRE(w.write_array(&att, 1u));
            REQUIRE(w.write_pod<uint32_t>(1u)); // subpassCount
            REQUIRE(w.write_pod<uint32_t>(0u)); // sp_flags
            REQUIRE(w.write_pod<uint32_t>(VK_PIPELINE_BIND_POINT_GRAPHICS));
            REQUIRE(w.write_pod<uint32_t>(0x2u)); // view_mask bit 1 -> needs >= 2 layers!
            REQUIRE(w.write_array<qiv::gfx::vk_wire::WireAttachmentRef2>(nullptr, 0u));
            const qiv::gfx::vk_wire::WireAttachmentRef2 col{
                0u, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u};
            REQUIRE(w.write_array(&col, 1u));
            REQUIRE(w.write_array<qiv::gfx::vk_wire::WireAttachmentRef2>(nullptr, 0u));
            REQUIRE(w.write_pod<uint32_t>(0u)); // has_ds
            qiv::gfx::vk_wire::WireAttachmentRef2 unused_ref{};
            unused_ref.attachment = VK_ATTACHMENT_UNUSED;
            REQUIRE(w.write_pod(unused_ref));
            REQUIRE(w.write_pod<uint32_t>(0u)); // has_ds_resolve
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod(unused_ref));
            REQUIRE(w.write_array<uint32_t>(nullptr, 0u));
            REQUIRE(w.write_array<qiv::gfx::vk_wire::WireSubpassDependency2>(nullptr, 0u));
            REQUIRE(w.write_array<uint32_t>(nullptr, 0u));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateRenderPass2, seq++), rr).vk_result ==
                    VK_SUCCESS);
            REQUIRE(rr->read_pod(rp_mv));
        }
        // 1-layer attachment view fails against view_mask=0x2 (highest bit 1 -> needs 2 layers).
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint64_t>(rp_mv));
        REQUIRE(w.write_pod<uint32_t>(32u));
        REQUIRE(w.write_pod<uint32_t>(32u));
        REQUIRE(w.write_pod<uint32_t>(1u));
        REQUIRE(w.write_array(&iv_1layer, 1u));
        REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateFramebuffer, seq++), rr).vk_result ==
                VK_ERROR_INITIALIZATION_FAILED);
        dec.destroy_all();
    }

    // #103: vkCmdClearColorImage requires VK_FORMAT_FEATURE_TRANSFER_DST_BIT on image format (01993).
    {
        mock_vk.vkGetPhysicalDeviceFormatProperties =
            [](VkPhysicalDevice, VkFormat fmt, VkFormatProperties* props) {
                props->linearTilingFeatures = 0u;
                props->optimalTilingFeatures =
                    (fmt == VK_FORMAT_R16G16B16A16_USCALED)
                        ? (VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT)
                        : (VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT |
                           VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT);
                props->bufferFeatures = VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT;
            };
        qiv::gfx::VulkanWireDecoder dec(make_svc());
        uint64_t seq = 1ULL;
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto fx = w2_setup_draw_state_fixture(dec, seq);
        uint64_t img_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_TYPE_2D));
            REQUIRE(w.write_pod<uint32_t>(VK_FORMAT_R16G16B16A16_USCALED));
            REQUIRE(w.write_pod<uint32_t>(16u));
            REQUIRE(w.write_pod<uint32_t>(16u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(VK_SAMPLE_COUNT_1_BIT));
            REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_TILING_OPTIMAL));
            REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_USAGE_TRANSFER_DST_BIT));
            REQUIRE(w.write_pod<uint32_t>(VK_SHARING_MODE_EXCLUSIVE));
            REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_LAYOUT_UNDEFINED));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateImage, seq++), rr).vk_result == VK_SUCCESS);
            REQUIRE(rr->read_pod(img_id));
        }
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint64_t>(img_id));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkGetImageMemoryRequirements, seq++), rr).vk_result ==
                    VK_SUCCESS);
        }
        uint64_t mem_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint64_t>(8192ULL));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint64_t>(0ULL));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkAllocateMemory, seq++), rr).vk_result == VK_SUCCESS);
            REQUIRE(rr->read_pod(mem_id));
        }
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint64_t>(img_id));
            REQUIRE(w.write_pod<uint64_t>(mem_id));
            REQUIRE(w.write_pod<uint64_t>(0ULL));
            REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkBindImageMemory, seq++), rr).vk_result == VK_SUCCESS);
        }
        const VkImageSubresourceRange rng{VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
        const VkClearColorValue cv{{0.0f, 0.0f, 0.0f, 1.0f}};
        VkImageMemoryBarrier to_dst{};
        to_dst.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        to_dst.srcAccessMask = 0u;
        to_dst.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        to_dst.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        to_dst.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        to_dst.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        to_dst.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        to_dst.image = reinterpret_cast<VkImage>(static_cast<uintptr_t>(img_id));
        to_dst.subresourceRange = rng;
        qiv::vk::QivVkCmdRecorder rec;
        REQUIRE(rec.begin(0u, nullptr));
        rec.cmd_pipeline_barrier(
            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0u,
            0u, nullptr, 0u, nullptr, 1u, &to_dst);
        rec.cmd_clear_color_image(
            reinterpret_cast<VkImage>(static_cast<uintptr_t>(img_id)),
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cv, 1u, &rng);
        REQUIRE(rec.end());
        REQUIRE(w2_dispatch(dec, rec.build_blob_packet(fx.cb_id, seq++), rr).vk_result ==
                VK_ERROR_INITIALIZATION_FAILED);
        dec.destroy_all();
    }

    // #104: RenderPass2 stencilLoadOp == CLEAR rejects read-only w_ds.layout even when separate stencilLayout is writable (02523).
    {
        mock_vk.vkGetPhysicalDeviceFormatProperties =
            [](VkPhysicalDevice, VkFormat, VkFormatProperties* props) {
                props->linearTilingFeatures = VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT;
                props->optimalTilingFeatures =
                    VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT |
                    VK_FORMAT_FEATURE_TRANSFER_DST_BIT | VK_FORMAT_FEATURE_TRANSFER_SRC_BIT |
                    VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
                props->bufferFeatures = VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT;
            };
        auto svc = make_svc();
        svc.host_caps.vk12_feature_bits |= qiv::gfx::kVk12FeatSeparateDepthStencilLayouts;
        qiv::gfx::VulkanWireDecoder dec(svc);
        uint64_t seq = 1ULL;
        std::optional<qiv::gfx::VkWireReader> rr;
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u));
        qiv::gfx::vk_wire::WireAttachmentDescription2 att{};
        att.format = VK_FORMAT_D32_SFLOAT_S8_UINT;
        att.samples = VK_SAMPLE_COUNT_1_BIT;
        att.load_op = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        att.store_op = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        att.stencil_load_op = VK_ATTACHMENT_LOAD_OP_CLEAR;
        att.stencil_store_op = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        att.initial_layout = VK_IMAGE_LAYOUT_UNDEFINED;
        att.final_layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
        REQUIRE(w.write_array(&att, 1u));
        REQUIRE(w.write_pod<uint32_t>(1u)); // subpassCount
        REQUIRE(w.write_pod<uint32_t>(0u)); // sp_flags
        REQUIRE(w.write_pod<uint32_t>(VK_PIPELINE_BIND_POINT_GRAPHICS));
        REQUIRE(w.write_pod<uint32_t>(0u)); // view_mask
        REQUIRE(w.write_array<qiv::gfx::vk_wire::WireAttachmentRef2>(nullptr, 0u));
        REQUIRE(w.write_array<qiv::gfx::vk_wire::WireAttachmentRef2>(nullptr, 0u));
        REQUIRE(w.write_array<qiv::gfx::vk_wire::WireAttachmentRef2>(nullptr, 0u));
        REQUIRE(w.write_pod<uint32_t>(1u)); // has_ds
        REQUIRE(w.write_pod(qiv::gfx::vk_wire::WireAttachmentRef2{
            0u, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL, VK_IMAGE_ASPECT_DEPTH_BIT,
            1u, VK_IMAGE_LAYOUT_GENERAL}));
        REQUIRE(w.write_pod<uint32_t>(0u)); // has_ds_resolve
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        qiv::gfx::vk_wire::WireAttachmentRef2 unused_ref{};
        unused_ref.attachment = VK_ATTACHMENT_UNUSED;
        REQUIRE(w.write_pod(unused_ref));
        REQUIRE(w.write_array<uint32_t>(nullptr, 0u));
        REQUIRE(w.write_array<qiv::gfx::vk_wire::WireSubpassDependency2>(nullptr, 0u));
        REQUIRE(w.write_array<uint32_t>(nullptr, 0u));
        REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateRenderPass2, seq++), rr).vk_result ==
                VK_ERROR_INITIALIZATION_FAILED);
        dec.destroy_all();
    }

    // #105: vkCmdBindVertexBuffers2 rejects VK_WHOLE_SIZE in pSizes without maintenance5 (03358).
    {
        auto svc = make_svc();
        svc.extended_dynamic_state_enabled = true;
        qiv::gfx::VulkanWireDecoder dec(svc);
        uint64_t seq = 1ULL;
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto fx = w2_setup_draw_state_fixture(dec, seq);
        const VkBuffer vb_h = reinterpret_cast<VkBuffer>(static_cast<uintptr_t>(fx.vbuf_id));
        const VkDeviceSize off = 0ULL;
        const VkDeviceSize whole = VK_WHOLE_SIZE;
        qiv::vk::QivVkCmdRecorder rec;
        REQUIRE(rec.begin(0u, nullptr));
        rec.cmd_bind_vertex_buffers2(0u, 1u, &vb_h, &off, &whole, nullptr);
        REQUIRE(rec.end());
        REQUIRE(w2_dispatch(dec, rec.build_blob_packet(fx.cb_id, seq++), rr).vk_result ==
                VK_ERROR_INITIALIZATION_FAILED);
        dec.destroy_all();
    }

    // #106: GLCompute SPIR-V shader with a non-BuiltIn Input variable (Lavapipe SEGV trigger) is rejected.
    {
        const std::vector<uint32_t> bad_comp_spv = {
            0x07230203u, 0x00010000u, 0x00080001u, 12u, 0u,
            (2u << 16) | 17u, 1u,                              // OpCapability Shader
            (3u << 16) | 14u, 0u, 1u,                          // OpMemoryModel Logical GLSL450
            (6u << 16) | 15u, 5u, 4u, 0x6E69616Du, 0u, 11u,    // OpEntryPoint GLCompute %4 "main" %11
            (6u << 16) | 16u, 4u, 17u, 1u, 1u, 1u,             // OpExecutionMode %4 LocalSize 1 1 1
            (2u << 16) | 19u, 2u,                              // %2 = OpTypeVoid
            (3u << 16) | 33u, 3u, 2u,                          // %3 = OpTypeFunction %2
            (4u << 16) | 21u, 6u, 32u, 0u,                     // %6 = OpTypeInt 32 0
            (4u << 16) | 23u, 7u, 6u, 3u,                      // %7 = OpTypeVector %6 3
            (4u << 16) | 32u, 8u, 1u, 7u,                      // %8 = OpTypePointer Input %7
            (4u << 16) | 59u, 8u, 11u, 1u,                     // %11 = OpVariable %8 Input (NO BuiltIn!)
            (5u << 16) | 54u, 2u, 4u, 0u, 3u,                  // %4 = OpFunction %2 None %3
            (2u << 16) | 248u, 5u,                             // %5 = OpLabel
            (1u << 16) | 253u,                                 // OpReturn
            (1u << 16) | 56u,                                  // OpFunctionEnd
        };
        qiv::gfx::VulkanWireDecoder dec(make_svc());
        uint64_t seq = 1ULL;
        std::optional<qiv::gfx::VkWireReader> rr;
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_bytes(
            reinterpret_cast<const uint8_t*>(bad_comp_spv.data()),
            bad_comp_spv.size() * sizeof(uint32_t)));
        REQUIRE(w2_dispatch(dec, w.finish_packet(QIV_VK_OP_vkCreateShaderModule, seq++), rr).vk_result ==
                VK_ERROR_INITIALIZATION_FAILED);
        dec.destroy_all();
    }

    REQUIRE(live_handles.load(std::memory_order_acquire) == 0u);
    REQUIRE(reg->global_handles.load(std::memory_order_acquire) == 0u);
}

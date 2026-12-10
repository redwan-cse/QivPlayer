// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <qiv/gfx/vk_wire_codec.hpp>

#include <cstdint>
#include <memory>
#include <span>
#include <type_traits>
#include <vector>

namespace qiv::gfx {

class VulkanResourceTable;
struct VulkanHostServices;

// Fixed-layout wire POD records shared between VulkanWireDecoder (Tasks 4-5) and
// the guest Vulkan 1.3 ICD (Task 6). All counts encoded via VkWireWriter::write_array<T>
// use a uint64_t element count; explicit uint32_t counts are documented per opcode below.
namespace vk_wire {

struct WirePushConstantRange {
    uint32_t stage_flags = 0u;
    uint32_t offset = 0u;
    uint32_t size = 0u;
};
static_assert(sizeof(WirePushConstantRange) == 12u);
static_assert(std::is_trivially_copyable_v<WirePushConstantRange>);
static_assert(std::has_unique_object_representations_v<WirePushConstantRange>);

struct WireDescriptorPoolSize {
    uint32_t type = 0u;
    uint32_t descriptor_count = 0u;
};
static_assert(sizeof(WireDescriptorPoolSize) == 8u);
static_assert(std::is_trivially_copyable_v<WireDescriptorPoolSize>);
static_assert(std::has_unique_object_representations_v<WireDescriptorPoolSize>);

struct WireDescriptorImageInfo {
    uint64_t sampler_id = 0ULL;
    uint64_t image_view_id = 0ULL;
    uint32_t image_layout = 0u;
    uint32_t pad0 = 0u;
};
static_assert(sizeof(WireDescriptorImageInfo) == 24u);
static_assert(std::is_trivially_copyable_v<WireDescriptorImageInfo>);
static_assert(std::has_unique_object_representations_v<WireDescriptorImageInfo>);

struct WireDescriptorBufferInfo {
    uint64_t buffer_id = 0ULL;
    uint64_t offset = 0ULL;
    uint64_t range = 0ULL;
};
static_assert(sizeof(WireDescriptorBufferInfo) == 24u);
static_assert(std::is_trivially_copyable_v<WireDescriptorBufferInfo>);
static_assert(std::has_unique_object_representations_v<WireDescriptorBufferInfo>);

struct WireDescriptorUpdateTemplateEntry {
    uint32_t dst_binding = 0u;
    uint32_t dst_array_element = 0u;
    uint32_t descriptor_count = 0u;
    uint32_t descriptor_type = 0u;
    uint32_t offset = 0u;
    uint32_t stride = 0u;
};
static_assert(sizeof(WireDescriptorUpdateTemplateEntry) == 24u);
static_assert(std::is_trivially_copyable_v<WireDescriptorUpdateTemplateEntry>);
static_assert(std::has_unique_object_representations_v<WireDescriptorUpdateTemplateEntry>);

struct WireAttachmentDescription {
    uint32_t flags = 0u;
    uint32_t format = 0u;
    uint32_t samples = 1u;
    uint32_t load_op = 0u;
    uint32_t store_op = 0u;
    uint32_t stencil_load_op = 0u;
    uint32_t stencil_store_op = 0u;
    uint32_t initial_layout = 0u;
    uint32_t final_layout = 0u;
};
static_assert(sizeof(WireAttachmentDescription) == 36u);
static_assert(std::is_trivially_copyable_v<WireAttachmentDescription>);
static_assert(std::has_unique_object_representations_v<WireAttachmentDescription>);

struct WireAttachmentRef {
    uint32_t attachment = 0u;
    uint32_t layout = 0u;
};
static_assert(sizeof(WireAttachmentRef) == 8u);
static_assert(std::is_trivially_copyable_v<WireAttachmentRef>);
static_assert(std::has_unique_object_representations_v<WireAttachmentRef>);

struct WireAttachmentRef2 {
    uint32_t attachment = 0u;
    uint32_t layout = 0u;
    uint32_t aspect_mask = 0u;
};
static_assert(sizeof(WireAttachmentRef2) == 12u);
static_assert(std::is_trivially_copyable_v<WireAttachmentRef2>);
static_assert(std::has_unique_object_representations_v<WireAttachmentRef2>);

struct WireSubpassDependency {
    uint32_t src_subpass = 0u;
    uint32_t dst_subpass = 0u;
    uint32_t src_stage_mask = 0u;
    uint32_t dst_stage_mask = 0u;
    uint32_t src_access_mask = 0u;
    uint32_t dst_access_mask = 0u;
    uint32_t dependency_flags = 0u;
};
static_assert(sizeof(WireSubpassDependency) == 28u);
static_assert(std::is_trivially_copyable_v<WireSubpassDependency>);
static_assert(std::has_unique_object_representations_v<WireSubpassDependency>);

struct WireSubpassDependency2 {
    uint32_t src_subpass = 0u;
    uint32_t dst_subpass = 0u;
    uint32_t src_stage_mask = 0u;
    uint32_t dst_stage_mask = 0u;
    uint32_t src_access_mask = 0u;
    uint32_t dst_access_mask = 0u;
    uint32_t dependency_flags = 0u;
    int32_t view_offset = 0;
};
static_assert(sizeof(WireSubpassDependency2) == 32u);
static_assert(std::is_trivially_copyable_v<WireSubpassDependency2>);
static_assert(std::has_unique_object_representations_v<WireSubpassDependency2>);

struct WireSpecMapEntry {
    uint32_t constant_id = 0u;
    uint32_t offset = 0u;
    uint32_t size = 0u;
    uint32_t pad0 = 0u;
};
static_assert(sizeof(WireSpecMapEntry) == 16u);
static_assert(std::is_trivially_copyable_v<WireSpecMapEntry>);
static_assert(std::has_unique_object_representations_v<WireSpecMapEntry>);

struct WireVertexInputBinding {
    uint32_t binding = 0u;
    uint32_t stride = 0u;
    uint32_t input_rate = 0u;
};
static_assert(sizeof(WireVertexInputBinding) == 12u);
static_assert(std::is_trivially_copyable_v<WireVertexInputBinding>);
static_assert(std::has_unique_object_representations_v<WireVertexInputBinding>);

struct WireVertexInputAttribute {
    uint32_t location = 0u;
    uint32_t binding = 0u;
    uint32_t format = 0u;
    uint32_t offset = 0u;
};
static_assert(sizeof(WireVertexInputAttribute) == 16u);
static_assert(std::is_trivially_copyable_v<WireVertexInputAttribute>);
static_assert(std::has_unique_object_representations_v<WireVertexInputAttribute>);

struct WireViewport {
    float x = 0.0f;
    float y = 0.0f;
    float width = 0.0f;
    float height = 0.0f;
    float min_depth = 0.0f;
    float max_depth = 1.0f;
};
static_assert(sizeof(WireViewport) == 24u);
static_assert(std::is_trivially_copyable_v<WireViewport>);
static_assert(std::is_standard_layout_v<WireViewport>);

struct WireRect2D {
    int32_t x = 0;
    int32_t y = 0;
    uint32_t width = 0u;
    uint32_t height = 0u;
};
static_assert(sizeof(WireRect2D) == 16u);
static_assert(std::is_trivially_copyable_v<WireRect2D>);
static_assert(std::has_unique_object_representations_v<WireRect2D>);

struct WireStencilOpState {
    uint32_t fail_op = 0u;
    uint32_t pass_op = 0u;
    uint32_t depth_fail_op = 0u;
    uint32_t compare_op = 0u;
    uint32_t compare_mask = 0u;
    uint32_t write_mask = 0u;
    uint32_t reference = 0u;
};
static_assert(sizeof(WireStencilOpState) == 28u);
static_assert(std::is_trivially_copyable_v<WireStencilOpState>);
static_assert(std::has_unique_object_representations_v<WireStencilOpState>);

struct WireColorBlendAttachment {
    uint32_t blend_enable = 0u;
    uint32_t src_color = 0u;
    uint32_t dst_color = 0u;
    uint32_t color_op = 0u;
    uint32_t src_alpha = 0u;
    uint32_t dst_alpha = 0u;
    uint32_t alpha_op = 0u;
    uint32_t color_write_mask = 0u;
};
static_assert(sizeof(WireColorBlendAttachment) == 32u);
static_assert(std::is_trivially_copyable_v<WireColorBlendAttachment>);
static_assert(std::has_unique_object_representations_v<WireColorBlendAttachment>);

struct WireBindMemoryEntry {
    uint64_t resource_id = 0ULL;
    uint64_t memory_id = 0ULL;
    uint64_t memory_offset = 0ULL;
};
static_assert(sizeof(WireBindMemoryEntry) == 24u);
static_assert(std::is_trivially_copyable_v<WireBindMemoryEntry>);
static_assert(std::has_unique_object_representations_v<WireBindMemoryEntry>);

} // namespace vk_wire

/*
 * Vulkan Wire Opcode Payload Reference (Task 4; consumed by Tasks 5 & 6)
 * ---------------------------------------------------------------------
 * Every request begins with QivVkPacketHeader (16 bytes).
 * Every reply begins with QivVkReplyHeader (16 bytes).
 * Opaque handles are uint64_t IDs assigned by host VulkanResourceTable (0 = VK_NULL_HANDLE).
 * Guest memoryTypeIndex uses the 2-type model: 0 = DEVICE_LOCAL, 1 = HOST_VISIBLE | HOST_COHERENT.
 *
 * - QIV_VK_OP_QIV_QUERY_HOST_CAPS:
 *   Req: (empty) -> Reply: QivVkHostCapsPayload (576 B)
 * - vkCreateBuffer:
 *   Req: u32 flags, u32 usage, u64 size, u32 sharingMode, u32 qfCount, u32[qfCount]
 *   Reply: u64 buffer_id
 * - vkDestroyBuffer:
 *   Req: u64 buffer_id -> Reply: (empty)
 * - vkGetBufferMemoryRequirements / 2 / 2KHR:
 *   Req: u64 buffer_id -> Reply: u64 size, u64 alignment, u32 memTypeBits, u32 prefersDed, u32 requiresDed, u32 reserved
 * - vkCreateBufferView:
 *   Req: u32 flags, u32 format, u64 buffer_id, u64 offset, u64 range -> Reply: u64 buffer_view_id
 * - vkDestroyBufferView:
 *   Req: u64 buffer_view_id -> Reply: (empty)
 * - vkCreateImage:
 *   Req: u32 flags, u32 imageType, u32 format, u32 w, u32 h, u32 d, u32 mipLevels, u32 arrayLayers,
 *        u32 samples, u32 tiling, u32 usage, u32 sharingMode, u32 initialLayout, u32 qfCount, u32[qfCount]
 *   Reply: u64 image_id, u32 host_format, u32 is_transcoded
 * - vkDestroyImage:
 *   Req: u64 image_id -> Reply: (empty)
 * - vkGetImageMemoryRequirements / 2 / 2KHR:
 *   Req: u64 image_id -> Reply: u64 size, u64 alignment, u32 memTypeBits, u32 prefersDed, u32 requiresDed, u32 reserved
 * - QIV_VK_OP_QIV_BIND_ANDROID_COLOR_BUFFER:
 *   Req: u32 angle_cb_id, u32 guest_vk_format, u32 guest_usage, u32 reserved
 *   Reply: u64 image_id, u32 width, u32 height
 * - vkCreateImageView:
 *   Req: u32 flags, u64 image_id, u32 viewType, u32 format, u32 swizzleR/G/B/A,
 *        u32 aspectMask, u32 baseMipLevel, u32 levelCount, u32 baseArrayLayer, u32 layerCount
 *   Reply: u64 image_view_id
 * - vkDestroyImageView / vkDestroySampler:
 *   Req: u64 handle_id -> Reply: (empty)
 * - vkCreateSampler:
 *   Req: u32 flags, u32 magFilter, u32 minFilter, u32 mipmapMode, u32 addrU, u32 addrV, u32 addrW,
 *        f32 mipLodBias, u32 anisotropyEnable, f32 maxAnisotropy, u32 compareEnable, u32 compareOp,
 *        f32 minLod, f32 maxLod, u32 borderColor, u32 unnormalizedCoordinates
 *   Reply: u64 sampler_id
 * - vkAllocateMemory:
 *   Req: u64 allocationSize, u32 memoryTypeIndex (0|1), u32 dedicatedType (0=none,1=buf,2=img), u64 dedicatedHandle
 *   Reply: u64 memory_id
 * - vkFreeMemory:
 *   Req: u64 memory_id -> Reply: (empty)
 * - vkBindBufferMemory / vkBindImageMemory:
 *   Req: u64 resource_id, u64 memory_id, u64 offset -> Reply: (empty)
 * - vkBindBufferMemory2 / 2KHR / vkBindImageMemory2 / 2KHR:
 *   Req: write_array<WireBindMemoryEntry> -> Reply: (empty)
 * - QIV_VK_OP_QIV_MEMORY_UPLOAD:
 *   Req: u64 memory_id, u64 offset, write_bytes(data) -> Reply: (empty)
 * - QIV_VK_OP_QIV_MEMORY_DOWNLOAD:
 *   Req: u64 memory_id, u64 offset, u64 size -> Reply: write_bytes(data)
 * - vkCreateShaderModule:
 *   Req: u32 flags, write_bytes(spirv_words) -> Reply: u64 shader_module_id
 * - vkDestroyShaderModule / vkDestroyDescriptorSetLayout / vkDestroyPipelineLayout / vkDestroyDescriptorPool /
 *   vkDestroyDescriptorUpdateTemplate(+KHR) / vkDestroyRenderPass / vkDestroyFramebuffer / vkDestroyPipeline /
 *   vkDestroyCommandPool / vkDestroyFence / vkDestroySemaphore / vkDestroyEvent / vkDestroyQueryPool:
 *   Req: u64 handle_id -> Reply: (empty)
 * - vkCreateDescriptorSetLayout:
 *   Req: u32 flags, u32 bindingCount, [u32 binding, u32 type, u32 count, u32 stageFlags, u32 immCount, u64[immCount]]...
 *   Reply: u64 dsl_id
 * - vkCreatePipelineLayout:
 *   Req: u32 flags, write_array<u64>(setLayouts), write_array<WirePushConstantRange> -> Reply: u64 layout_id
 * - vkCreateDescriptorPool:
 *   Req: u32 flags, u32 maxSets, u32 maxInlineUniformBlockBindings, write_array<WireDescriptorPoolSize>
 *   Reply: u64 pool_id
 * - vkResetDescriptorPool:
 *   Req: u64 pool_id, u32 flags -> Reply: (empty)
 * - vkAllocateDescriptorSets:
 *   Req: u64 pool_id, write_array<u64>(setLayouts) -> Reply: write_array<u64>(set_ids)
 * - vkFreeDescriptorSets:
 *   Req: u64 pool_id, write_array<u64>(set_ids) -> Reply: (empty)
 * - vkUpdateDescriptorSets:
 *   Req: u32 writeCount, [u64 dstSet, u32 dstBinding, u32 dstArrayElem, u32 count, u32 type, u32 kind(0=img,1=buf,2=texel,3=inline), payload]...,
 *        u32 copyCount, [u64 srcSet, u32 srcBinding, u32 srcArrayElem, u64 dstSet, u32 dstBinding, u32 dstArrayElem, u32 count]...
 *   Reply: (empty)
 * - vkCreateDescriptorUpdateTemplate (+KHR):
 *   Req: u32 flags, u32 templateType, u64 dsl_id, u32 bindPoint, u64 pipeLayout_id, u32 set,
 *        write_array<WireDescriptorUpdateTemplateEntry>
 *   Reply: u64 template_id
 * - vkUpdateDescriptorSetWithTemplate (+KHR):
 *   Req: u64 set_id, u64 template_id, [slot payloads in template order] -> Reply: (empty)
 * - vkCreateRenderPass:
 *   Req: u32 flags, write_array<WireAttachmentDescription>, u32 subpassCount, subpasses..., write_array<WireSubpassDependency>
 *   Reply: u64 render_pass_id
 * - vkCreateRenderPass2 (+KHR):
 *   Req: u32 flags, write_array<WireAttachmentDescription>, u32 subpassCount, subpasses2..., write_array<WireSubpassDependency2>, write_array<u32>(correlatedViewMasks)
 *   Reply: u64 render_pass_id
 * - vkCreateFramebuffer:
 *   Req: u32 flags, u64 rp_id, u32 w, u32 h, u32 layers, write_array<u64>(views), [if IMAGELESS: u32 attCount, attInfos...]
 *   Reply: u64 framebuffer_id
 * - vkCreateComputePipelines:
 *   Req: u64 cache_id, u32 count, [u32 flags, u32 stageFlags, u32 stageBit, u64 module_id, string entry, u32 hasSpec, (spec), u64 layout_id, u64 basePipe, i32 baseIdx]...
 *   Reply: write_array<u64>(pipeline_ids)
 * - vkCreateGraphicsPipelines:
 *   Req: u64 cache_id, u32 count, [flags, stages, vertexInput, inputAssembly, tess, viewport, raster, msaa, depthStencil, colorBlend, dynamic, layout, rp, subpass, base, renderingInfo]...
 *   Reply: write_array<u64>(pipeline_ids)
 * - vkCreateCommandPool:
 *   Req: u32 flags, u32 queueFamilyIndex -> Reply: u64 cmd_pool_id
 * - vkResetCommandPool:
 *   Req: u64 cmd_pool_id, u32 flags -> Reply: (empty)
 * - vkAllocateCommandBuffers:
 *   Req: u64 cmd_pool_id, u32 level, u32 count -> Reply: write_array<u64>(cmd_buf_ids)
 * - vkFreeCommandBuffers:
 *   Req: u64 cmd_pool_id, write_array<u64>(cmd_buf_ids) -> Reply: (empty)
 * - vkCreateFence:
 *   Req: u32 flags -> Reply: u64 fence_id
 * - vkResetFences:
 *   Req: write_array<u64>(fence_ids) -> Reply: (empty)
 * - vkGetFenceStatus:
 *   Req: u64 fence_id -> Reply: (empty, vk_result = VK_SUCCESS | VK_NOT_READY | VK_ERROR_*)
 * - vkWaitForFences:
 *   Req: write_array<u64>(fence_ids), u32 waitAll, u64 timeoutNs -> Reply: (empty, vk_result = VK_SUCCESS | VK_TIMEOUT | VK_ERROR_*)
 * - vkCreateSemaphore:
 *   Req: u32 flags, u32 semaphoreType (0=BINARY,1=TIMELINE), u64 initialValue -> Reply: u64 semaphore_id
 * - vkGetSemaphoreCounterValue (+KHR):
 *   Req: u64 semaphore_id -> Reply: u64 counterValue
 * - vkWaitSemaphores (+KHR):
 *   Req: u32 flags, write_array<u64>(semaphore_ids), write_array<u64>(values), u64 timeoutNs -> Reply: (empty)
 * - vkSignalSemaphore (+KHR):
 *   Req: u64 semaphore_id, u64 value -> Reply: (empty)
 * - vkCreateEvent / vkSetEvent / vkResetEvent / vkGetEventStatus:
 *   Create Req: u32 flags -> Reply: u64 event_id; Ops Req: u64 event_id -> Reply: (empty, vk_result)
 * - vkCreateQueryPool:
 *   Req: u32 flags, u32 queryType, u32 queryCount, u32 pipelineStats -> Reply: u64 query_pool_id
 * - vkGetQueryPoolResults:
 *   Req: u64 qp_id, u32 firstQuery, u32 queryCount, u64 dataSize, u64 stride, u32 flags -> Reply: write_bytes(results)
 * - vkResetQueryPool:
 *   Req: u64 qp_id, u32 firstQuery, u32 queryCount -> Reply: (empty)
 */

class VulkanWireDecoder {
public:
    explicit VulkanWireDecoder(VulkanHostServices services);
    ~VulkanWireDecoder();

    VulkanWireDecoder(const VulkanWireDecoder&) = delete;
    VulkanWireDecoder& operator=(const VulkanWireDecoder&) = delete;
    VulkanWireDecoder(VulkanWireDecoder&&) = delete;
    VulkanWireDecoder& operator=(VulkanWireDecoder&&) = delete;

    // Decodes a single validated wire packet into `out_reply` (always starting with QivVkReplyHeader).
    // Returns false only when the outer packet header is invalid or the opcode is unsupported.
    [[nodiscard]] bool dispatch_packet(
        std::span<const uint8_t> req,
        std::vector<uint8_t>& out_reply);

    void request_abort() noexcept;
    void destroy_all() noexcept;

    [[nodiscard]] VulkanResourceTable& resource_table() noexcept;
    [[nodiscard]] const VulkanResourceTable& resource_table() const noexcept;
    [[nodiscard]] uint64_t last_serial() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace qiv::gfx

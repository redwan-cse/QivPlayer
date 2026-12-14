// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <qiv/gfx/vk_wire_codec.hpp>
#include <qiv/gfx/vk_wire_types.hpp>

#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace qiv::gfx {

class VulkanResourceTable;
struct VulkanHostServices;

/*
 * Vulkan Wire Opcode Payload Reference (Tasks 4 & 5; consumed by Task 6)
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
 *   Req: u32 angle_cb_id, u32 guest_vk_format, u32 guest_usage, u32 reserved, u8 cb_token[16]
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
 *   Req: u32 flags, write_array<WireAttachmentDescription2>, u32 subpassCount, subpasses2..., write_array<WireSubpassDependency2>, write_array<u32>(correlatedViewMasks)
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
 *
 * --- Task 5 Command Replay, Queue Submit & Async Android Swapchain Present ---
 * - QIV_VK_OP_vkQueueSubmit:
 *   Req: u32 submitCount, u64 fence_id (0=null),
 *        [write_array<u64>(waitSems), write_array<u32>(waitDstStageMasks),
 *         write_array<u64>(cmdBufs), write_array<u64>(signalSems),
 *         u8 hasTimelineValues, (if !=0: write_array<u64>(waitVals), write_array<u64>(signalVals))]...
 *   Reply: (empty)
 * - QIV_VK_OP_vkQueueSubmit2 (+KHR):
 *   Req: u32 submitCount, u64 fence_id (0=null),
 *        [u32 flags, write_array<WireSemaphoreSubmitInfo>(waits),
 *         write_array<WireCommandBufferSubmitInfo>(cmdBufs),
 *         write_array<WireSemaphoreSubmitInfo>(signals)]...
 *   Reply: (empty)
 * - QIV_VK_OP_QIV_SIGNAL_RELEASE_ANDROID_IMAGE:
 *   Req: u64 image_id, write_array<u64>(waitSemaphoreIds) -> Reply: (empty, async via VulkanSyncThread)
 * - QIV_VK_OP_QIV_ACQUIRE_ANDROID_IMAGE:
 *   Req: u64 image_id, u64 semaphore_id (0=null), u64 fence_id (0=null) -> Reply: (empty)
 * - QIV_VK_OP_QIV_CMD_BUFFER_BLOB:
 *   Req: u64 cmd_buf_id, u32 begin_flags, u32 has_inheritance,
 *        (if has_inheritance!=0: u64 rp_id, u32 subpass, u64 fb_id, u32 occQueryEnable, u32 queryFlags, u32 pipeStats,
 *         u8 hasRenderingInheritance, [if !=0: u32 renFlags, u32 viewMask, write_array<u32>(colorFmts), u32 depthFmt, u32 stencilFmt, u32 samples]),
 *        u32 cmd_count, write_bytes(cmd_stream) -> Reply: (empty)
 *   Each entry in cmd_stream begins with u32 cmd_opcode (QivVkOpcode) followed by:
 *   - 32 scalar POD commands: exact QivVkPodCmd* struct from vk_qiv_pod_codecs.hpp
 *     (for BindIndexBuffer/DrawIndirect/DrawIndirectCount/DispatchIndirect/FillBuffer/BeginQuery/EndQuery/ResetQueryPool/WriteTimestamp,
 *      the u64 buffer/dstBuffer/countBuffer/queryPool fields carry guest resource IDs)
 *   - vkCmdBindPipeline: u32 bindPoint, u64 pipeline_id
 *   - vkCmdBindDescriptorSets: u32 bindPoint, u64 layout_id, u32 firstSet, write_array<u64>(setIds), write_array<u32>(dynOffsets)
 *   - vkCmdPushConstants: u64 layout_id, u32 stageFlags, u32 offset, write_bytes(values)
 *   - vkCmdBindVertexBuffers: u32 firstBinding, write_array<u64>(bufIds), write_array<u64>(offsets)
 *   - vkCmdBindVertexBuffers2 (+EXT): u32 firstBinding, write_array<u64>(bufIds), write_array<u64>(offsets), write_array<u64>(sizes), write_array<u64>(strides)
 *   - vkCmdSetViewport: u32 firstViewport, write_array<WireViewport>
 *   - vkCmdSetScissor: u32 firstScissor, write_array<WireRect2D>
 *   - vkCmdSetViewportWithCount (+EXT): write_array<WireViewport>
 *   - vkCmdSetScissorWithCount (+EXT): write_array<WireRect2D>
 *   - vkCmdSetBlendConstants: f32[4]
 *   - vkCmdSetDeviceMask (+KHR): u32 deviceMask
 *   - vkCmdDispatchBase (+KHR): u32 baseX, u32 baseY, u32 baseZ, u32 groupCountX, u32 groupCountY, u32 groupCountZ
 *   - vkCmdBeginRenderPass: u64 rp_id, u64 fb_id, WireRect2D renderArea, u32 contents, write_array<WireClearValue>
 *   - vkCmdBeginRenderPass2 (+KHR): u64 rp_id, u64 fb_id, WireRect2D renderArea, u32 contents, write_array<WireClearValue>, write_array<u64>(imagelessViewIds)
 *   - vkCmdNextSubpass / 2 / 2KHR: u32 contents
 *   - vkCmdEndRenderPass / 2 / 2KHR: (empty)
 *   - vkCmdBeginRendering (+KHR): u32 flags, WireRect2D renderArea, u32 layerCount, u32 viewMask,
 *     write_array<WireRenderingAttachment>(colors), u8 hasDepth, [WireRenderingAttachment], u8 hasStencil, [WireRenderingAttachment]
 *   - vkCmdEndRendering (+KHR): (empty)
 *   - vkCmdExecuteCommands: write_array<u64>(secondaryCmdBufIds)
 *   - vkCmdCopyBuffer / 2 / 2KHR: u64 srcBufId, u64 dstBufId, write_array<WireBufferCopy>
 *   - vkCmdCopyImage / 2 / 2KHR: u64 srcImgId, u32 srcLayout, u64 dstImgId, u32 dstLayout, write_array<WireImageCopy>
 *   - vkCmdCopyBufferToImage / 2 / 2KHR: u64 srcBufId, u64 dstImgId, u32 dstLayout, write_array<WireBufferImageCopy>
 *   - vkCmdCopyImageToBuffer / 2 / 2KHR: u64 srcImgId, u32 srcLayout, u64 dstBufId, write_array<WireBufferImageCopy>
 *   - vkCmdBlitImage / 2 / 2KHR: u64 srcImgId, u32 srcLayout, u64 dstImgId, u32 dstLayout, write_array<WireImageBlit>, u32 filter
 *   - vkCmdResolveImage / 2 / 2KHR: u64 srcImgId, u32 srcLayout, u64 dstImgId, u32 dstLayout, write_array<WireImageResolve>
 *   - vkCmdUpdateBuffer: u64 dstBufId, u64 dstOffset, write_bytes(data)
 *   - vkCmdClearColorImage: u64 imgId, u32 layout, WireClearValue color, write_array<WireImageSubresourceRange>
 *   - vkCmdClearDepthStencilImage: u64 imgId, u32 layout, f32 depth, u32 stencil, write_array<WireImageSubresourceRange>
 *   - vkCmdClearAttachments: write_array<WireClearAttachment>, write_array<WireClearRect>
 *   - vkCmdPipelineBarrier: u32 srcStage, u32 dstStage, u32 depFlags, write_array<WireMemoryBarrier>, write_array<WireBufferMemoryBarrier>, write_array<WireImageMemoryBarrier>
 *   - vkCmdPipelineBarrier2 (+KHR): u32 depFlags, write_array<WireMemoryBarrier2>, write_array<WireBufferMemoryBarrier2>, write_array<WireImageMemoryBarrier2>
 *   - vkCmdSetEvent / vkCmdResetEvent: u64 event_id, u32 stageMask
 *   - vkCmdWaitEvents: write_array<u64>(eventIds), u32 srcStage, u32 dstStage, write_array<WireMemoryBarrier>, write_array<WireBufferMemoryBarrier>, write_array<WireImageMemoryBarrier>
 *   - vkCmdSetEvent2 (+KHR): u64 event_id, u32 depFlags, write_array<WireMemoryBarrier2>, write_array<WireBufferMemoryBarrier2>, write_array<WireImageMemoryBarrier2>
 *   - vkCmdResetEvent2 (+KHR): u64 event_id, u64 stageMask
 *   - vkCmdWaitEvents2 (+KHR): write_array<u64>(eventIds), [u32 depFlags, write_array<WireMemoryBarrier2>, write_array<WireBufferMemoryBarrier2>, write_array<WireImageMemoryBarrier2>] * eventCount
 *   - vkCmdWriteTimestamp2 (+KHR): u64 stage, u64 query_pool_id, u32 query
 *   - vkCmdCopyQueryPoolResults: u64 qp_id, u32 firstQuery, u32 queryCount, u64 dstBufId, u64 dstOffset, u64 stride, u32 flags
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
    [[nodiscard]] bool session_poisoned() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace qiv::gfx

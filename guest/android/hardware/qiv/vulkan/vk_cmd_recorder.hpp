// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <qiv/gfx/vk_wire_codec.hpp>
#include <qiv/gfx/vk_wire_types.hpp>
#include "vk_qiv_opcodes.h"
#include "vk_qiv_pod_codecs.hpp"

#include <vulkan/vulkan.h>

#include <cstdint>
#include <vector>

namespace qiv::vk {

// Portable C++23 command buffer recorder packing Vulkan 1.0-1.3 vkCmd* calls
// into QIV_VK_OP_QIV_CMD_BUFFER_BLOB wire packets for host VulkanCmdReplay.
class QivVkCmdRecorder {
public:
    using CmdBufIdFn = uint64_t (*)(VkCommandBuffer) noexcept;

    QivVkCmdRecorder() noexcept : stream_(false) {}

    explicit QivVkCmdRecorder(CmdBufIdFn resolve_cb) noexcept
        : resolve_cb_(resolve_cb), stream_(false) {}

    void set_cmd_buf_resolver(CmdBufIdFn resolve_cb) noexcept { resolve_cb_ = resolve_cb; }

    void reset() noexcept;
    [[nodiscard]] bool begin(
        VkCommandBufferUsageFlags flags,
        const VkCommandBufferInheritanceInfo* pInheritanceInfo = nullptr);
    [[nodiscard]] bool end() noexcept;

    [[nodiscard]] bool is_recording() const noexcept { return recording_; }
    [[nodiscard]] bool has_ended() const noexcept { return ended_; }
    [[nodiscard]] bool ok() const noexcept { return ok_ && stream_.ok(); }
    [[nodiscard]] uint32_t cmd_count() const noexcept { return cmd_count_; }

    // Serializes the recorded begin flags, optional inheritance metadata, and
    // command stream into a full QIV_VK_OP_QIV_CMD_BUFFER_BLOB request packet.
    [[nodiscard]] std::vector<uint8_t> build_blob_packet(
        uint64_t cmd_buf_id,
        uint64_t sync_id = 0ULL) const;

    void cmd_bind_pipeline(VkPipelineBindPoint pipelineBindPoint, VkPipeline pipeline);
    void cmd_set_viewport(uint32_t firstViewport, uint32_t viewportCount, const VkViewport* pViewports);
    void cmd_set_scissor(uint32_t firstScissor, uint32_t scissorCount, const VkRect2D* pScissors);
    void cmd_set_line_width(float lineWidth);
    void cmd_set_depth_bias(float depthBiasConstantFactor, float depthBiasClamp, float depthBiasSlopeFactor);
    void cmd_set_blend_constants(const float blendConstants[4]);
    void cmd_set_depth_bounds(float minDepthBounds, float maxDepthBounds);
    void cmd_set_stencil_compare_mask(VkStencilFaceFlags faceMask, uint32_t compareMask);
    void cmd_set_stencil_write_mask(VkStencilFaceFlags faceMask, uint32_t writeMask);
    void cmd_set_stencil_reference(VkStencilFaceFlags faceMask, uint32_t reference);
    void cmd_bind_descriptor_sets(
        VkPipelineBindPoint pipelineBindPoint,
        VkPipelineLayout layout,
        uint32_t firstSet,
        uint32_t descriptorSetCount,
        const VkDescriptorSet* pDescriptorSets,
        uint32_t dynamicOffsetCount,
        const uint32_t* pDynamicOffsets);
    void cmd_bind_index_buffer(VkBuffer buffer, VkDeviceSize offset, VkIndexType indexType);
    void cmd_bind_vertex_buffers(
        uint32_t firstBinding,
        uint32_t bindingCount,
        const VkBuffer* pBuffers,
        const VkDeviceSize* pOffsets);
    void cmd_draw(uint32_t vertexCount, uint32_t instanceCount, uint32_t firstVertex, uint32_t firstInstance);
    void cmd_draw_indexed(
        uint32_t indexCount,
        uint32_t instanceCount,
        uint32_t firstIndex,
        int32_t vertexOffset,
        uint32_t firstInstance);
    void cmd_draw_indirect(VkBuffer buffer, VkDeviceSize offset, uint32_t drawCount, uint32_t stride);
    void cmd_draw_indexed_indirect(VkBuffer buffer, VkDeviceSize offset, uint32_t drawCount, uint32_t stride);
    void cmd_dispatch(uint32_t groupCountX, uint32_t groupCountY, uint32_t groupCountZ);
    void cmd_dispatch_indirect(VkBuffer buffer, VkDeviceSize offset);
    void cmd_copy_buffer(VkBuffer srcBuffer, VkBuffer dstBuffer, uint32_t regionCount, const VkBufferCopy* pRegions);
    void cmd_copy_image(
        VkImage srcImage,
        VkImageLayout srcImageLayout,
        VkImage dstImage,
        VkImageLayout dstImageLayout,
        uint32_t regionCount,
        const VkImageCopy* pRegions);
    void cmd_blit_image(
        VkImage srcImage,
        VkImageLayout srcImageLayout,
        VkImage dstImage,
        VkImageLayout dstImageLayout,
        uint32_t regionCount,
        const VkImageBlit* pRegions,
        VkFilter filter);
    void cmd_copy_buffer_to_image(
        VkBuffer srcBuffer,
        VkImage dstImage,
        VkImageLayout dstImageLayout,
        uint32_t regionCount,
        const VkBufferImageCopy* pRegions);
    void cmd_copy_image_to_buffer(
        VkImage srcImage,
        VkImageLayout srcImageLayout,
        VkBuffer dstBuffer,
        uint32_t regionCount,
        const VkBufferImageCopy* pRegions);
    void cmd_update_buffer(VkBuffer dstBuffer, VkDeviceSize dstOffset, VkDeviceSize dataSize, const void* pData);
    void cmd_fill_buffer(VkBuffer dstBuffer, VkDeviceSize dstOffset, VkDeviceSize size, uint32_t data);
    void cmd_clear_color_image(
        VkImage image,
        VkImageLayout imageLayout,
        const VkClearColorValue* pColor,
        uint32_t rangeCount,
        const VkImageSubresourceRange* pRanges);
    void cmd_clear_depth_stencil_image(
        VkImage image,
        VkImageLayout imageLayout,
        const VkClearDepthStencilValue* pDepthStencil,
        uint32_t rangeCount,
        const VkImageSubresourceRange* pRanges);
    void cmd_clear_attachments(
        uint32_t attachmentCount,
        const VkClearAttachment* pAttachments,
        uint32_t rectCount,
        const VkClearRect* pRects);
    void cmd_resolve_image(
        VkImage srcImage,
        VkImageLayout srcImageLayout,
        VkImage dstImage,
        VkImageLayout dstImageLayout,
        uint32_t regionCount,
        const VkImageResolve* pRegions);
    void cmd_set_event(VkEvent event, VkPipelineStageFlags stageMask);
    void cmd_reset_event(VkEvent event, VkPipelineStageFlags stageMask);
    void cmd_wait_events(
        uint32_t eventCount,
        const VkEvent* pEvents,
        VkPipelineStageFlags srcStageMask,
        VkPipelineStageFlags dstStageMask,
        uint32_t memoryBarrierCount,
        const VkMemoryBarrier* pMemoryBarriers,
        uint32_t bufferMemoryBarrierCount,
        const VkBufferMemoryBarrier* pBufferMemoryBarriers,
        uint32_t imageMemoryBarrierCount,
        const VkImageMemoryBarrier* pImageMemoryBarriers);
    void cmd_pipeline_barrier(
        VkPipelineStageFlags srcStageMask,
        VkPipelineStageFlags dstStageMask,
        VkDependencyFlags dependencyFlags,
        uint32_t memoryBarrierCount,
        const VkMemoryBarrier* pMemoryBarriers,
        uint32_t bufferMemoryBarrierCount,
        const VkBufferMemoryBarrier* pBufferMemoryBarriers,
        uint32_t imageMemoryBarrierCount,
        const VkImageMemoryBarrier* pImageMemoryBarriers);
    void cmd_begin_query(VkQueryPool queryPool, uint32_t query, VkQueryControlFlags flags);
    void cmd_end_query(VkQueryPool queryPool, uint32_t query);
    void cmd_reset_query_pool(VkQueryPool queryPool, uint32_t firstQuery, uint32_t queryCount);
    void cmd_write_timestamp(VkPipelineStageFlagBits pipelineStage, VkQueryPool queryPool, uint32_t query);
    void cmd_copy_query_pool_results(
        VkQueryPool queryPool,
        uint32_t firstQuery,
        uint32_t queryCount,
        VkBuffer dstBuffer,
        VkDeviceSize dstOffset,
        VkDeviceSize stride,
        VkQueryResultFlags flags);
    void cmd_push_constants(
        VkPipelineLayout layout,
        VkShaderStageFlags stageFlags,
        uint32_t offset,
        uint32_t size,
        const void* pValues);
    void cmd_begin_render_pass(const VkRenderPassBeginInfo* pRenderPassBegin, VkSubpassContents contents);
    void cmd_next_subpass(VkSubpassContents contents);
    void cmd_end_render_pass();
    void cmd_execute_commands(uint32_t commandBufferCount, const VkCommandBuffer* pCommandBuffers);

    // Vulkan 1.1+
    void cmd_set_device_mask(uint32_t deviceMask);
    void cmd_dispatch_base(
        uint32_t baseGroupX,
        uint32_t baseGroupY,
        uint32_t baseGroupZ,
        uint32_t groupCountX,
        uint32_t groupCountY,
        uint32_t groupCountZ);

    // Vulkan 1.2+
    void cmd_draw_indirect_count(
        VkBuffer buffer,
        VkDeviceSize offset,
        VkBuffer countBuffer,
        VkDeviceSize countBufferOffset,
        uint32_t maxDrawCount,
        uint32_t stride);
    void cmd_draw_indexed_indirect_count(
        VkBuffer buffer,
        VkDeviceSize offset,
        VkBuffer countBuffer,
        VkDeviceSize countBufferOffset,
        uint32_t maxDrawCount,
        uint32_t stride);
    void cmd_begin_render_pass2(
        const VkRenderPassBeginInfo* pRenderPassBegin,
        const VkSubpassBeginInfo* pSubpassBeginInfo);
    void cmd_next_subpass2(const VkSubpassBeginInfo* pSubpassBeginInfo, const VkSubpassEndInfo* pSubpassEndInfo);
    void cmd_end_render_pass2(const VkSubpassEndInfo* pSubpassEndInfo);

    // Vulkan 1.3+ / Synchronization2 / DynamicRendering / CopyCommands2 / ExtendedDynamicState[2]
    void cmd_pipeline_barrier2(const VkDependencyInfo* pDependencyInfo);
    void cmd_set_event2(VkEvent event, const VkDependencyInfo* pDependencyInfo);
    void cmd_reset_event2(VkEvent event, VkPipelineStageFlags2 stageMask);
    void cmd_wait_events2(uint32_t eventCount, const VkEvent* pEvents, const VkDependencyInfo* pDependencyInfos);
    void cmd_write_timestamp2(VkPipelineStageFlags2 stage, VkQueryPool queryPool, uint32_t query);
    void cmd_copy_buffer2(const VkCopyBufferInfo2* pCopyBufferInfo);
    void cmd_copy_image2(const VkCopyImageInfo2* pCopyImageInfo);
    void cmd_copy_buffer_to_image2(const VkCopyBufferToImageInfo2* pCopyBufferToImageInfo);
    void cmd_copy_image_to_buffer2(const VkCopyImageToBufferInfo2* pCopyImageToBufferInfo);
    void cmd_blit_image2(const VkBlitImageInfo2* pBlitImageInfo);
    void cmd_resolve_image2(const VkResolveImageInfo2* pResolveImageInfo);
    void cmd_begin_rendering(const VkRenderingInfo* pRenderingInfo);
    void cmd_end_rendering();
    void cmd_set_cull_mode(VkCullModeFlags cullMode);
    void cmd_set_front_face(VkFrontFace frontFace);
    void cmd_set_primitive_topology(VkPrimitiveTopology primitiveTopology);
    void cmd_set_viewport_with_count(uint32_t viewportCount, const VkViewport* pViewports);
    void cmd_set_scissor_with_count(uint32_t scissorCount, const VkRect2D* pScissors);
    void cmd_bind_vertex_buffers2(
        uint32_t firstBinding,
        uint32_t bindingCount,
        const VkBuffer* pBuffers,
        const VkDeviceSize* pOffsets,
        const VkDeviceSize* pSizes,
        const VkDeviceSize* pStrides);
    void cmd_set_depth_test_enable(VkBool32 depthTestEnable);
    void cmd_set_depth_write_enable(VkBool32 depthWriteEnable);
    void cmd_set_depth_compare_op(VkCompareOp depthCompareOp);
    void cmd_set_depth_bounds_test_enable(VkBool32 depthBoundsTestEnable);
    void cmd_set_stencil_test_enable(VkBool32 stencilTestEnable);
    void cmd_set_stencil_op(
        VkStencilFaceFlags faceMask,
        VkStencilOp failOp,
        VkStencilOp passOp,
        VkStencilOp depthFailOp,
        VkCompareOp compareOp);
    void cmd_set_rasterizer_discard_enable(VkBool32 rasterizerDiscardEnable);
    void cmd_set_depth_bias_enable(VkBool32 depthBiasEnable);
    void cmd_set_primitive_restart_enable(VkBool32 primitiveRestartEnable);

private:
    struct InheritanceData {
        bool present = false;
        uint64_t render_pass_id = 0ULL;
        uint32_t subpass = 0u;
        uint64_t framebuffer_id = 0ULL;
        uint32_t occlusion_query_enable = 0u;
        uint32_t query_flags = 0u;
        uint32_t pipeline_statistics = 0u;
        bool has_rendering_inh = false;
        uint32_t rendering_flags = 0u;
        uint32_t view_mask = 0u;
        std::vector<uint32_t> color_attachment_formats;
        uint32_t depth_attachment_format = 0u;
        uint32_t stencil_attachment_format = 0u;
        uint32_t rasterization_samples = 1u;
    };

    [[nodiscard]] bool ensure_recording() noexcept;
    void fail() noexcept;
    [[nodiscard]] uint64_t resolve_cmd_buf(VkCommandBuffer cb) const noexcept;
    [[nodiscard]] bool write_dep_v1_arrays(
        uint32_t memoryBarrierCount,
        const VkMemoryBarrier* pMemoryBarriers,
        uint32_t bufferMemoryBarrierCount,
        const VkBufferMemoryBarrier* pBufferMemoryBarriers,
        uint32_t imageMemoryBarrierCount,
        const VkImageMemoryBarrier* pImageMemoryBarriers);
    [[nodiscard]] bool write_dep_v2(const VkDependencyInfo& dep);

    CmdBufIdFn resolve_cb_ = nullptr;
    qiv::gfx::VkWireWriter stream_;
    InheritanceData inheritance_{};
    uint32_t begin_flags_ = 0u;
    uint32_t cmd_count_ = 0u;
    bool recording_ = false;
    bool ended_ = false;
    bool ok_ = true;
};

template <typename NextSyncIdFn, typename FlushMappedFn, typename SendPacketFn>
[[nodiscard]] inline VkResult end_command_buffer_with_sync(
    QivVkCmdRecorder& recorder,
    uint64_t host_cb_id,
    NextSyncIdFn&& next_sync_id_fn,
    FlushMappedFn&& flush_mapped_fn,
    SendPacketFn&& send_packet_fn) {
    if (!recorder.end()) {
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    if (const VkResult up_res = flush_mapped_fn(); up_res != VK_SUCCESS) {
        return up_res;
    }
    const std::vector<uint8_t> pkt = recorder.build_blob_packet(host_cb_id, next_sync_id_fn());
    if (pkt.empty()) {
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    return send_packet_fn(pkt);
}

} // namespace qiv::vk

// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "vk_cmd_recorder.hpp"

#include <cstring>

namespace qiv::vk {

namespace {

template <typename HandleT>
[[nodiscard]] inline uint64_t to_wire_id(HandleT h) noexcept {
    if (h == VK_NULL_HANDLE) {
        return 0ULL;
    }
    return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(h));
}

[[nodiscard]] inline qiv::gfx::vk_wire::WireRect2D pack_rect2d(const VkRect2D& r) noexcept {
    return {r.offset.x, r.offset.y, r.extent.width, r.extent.height};
}

[[nodiscard]] inline qiv::gfx::vk_wire::WireViewport pack_viewport(const VkViewport& v) noexcept {
    return {v.x, v.y, v.width, v.height, v.minDepth, v.maxDepth};
}

[[nodiscard]] inline qiv::gfx::vk_wire::WireImageSubresourceLayers pack_layers(
    const VkImageSubresourceLayers& l) noexcept {
    return {static_cast<uint32_t>(l.aspectMask), l.mipLevel, l.baseArrayLayer, l.layerCount};
}

[[nodiscard]] inline qiv::gfx::vk_wire::WireImageSubresourceRange pack_range(
    const VkImageSubresourceRange& r) noexcept {
    return {
        static_cast<uint32_t>(r.aspectMask),
        r.baseMipLevel,
        r.levelCount,
        r.baseArrayLayer,
        r.layerCount,
    };
}

[[nodiscard]] inline qiv::gfx::vk_wire::WireOffset3D pack_offset3d(const VkOffset3D& o) noexcept {
    return {o.x, o.y, o.z};
}

[[nodiscard]] inline qiv::gfx::vk_wire::WireExtent3D pack_extent3d(const VkExtent3D& e) noexcept {
    return {e.width, e.height, e.depth};
}

[[nodiscard]] inline qiv::gfx::vk_wire::WireClearValue pack_clear_value(const VkClearValue& cv) noexcept {
    qiv::gfx::vk_wire::WireClearValue out{};
    static_assert(sizeof(out.words) == sizeof(cv));
    std::memcpy(out.words, &cv, sizeof(out.words));
    return out;
}

[[nodiscard]] inline qiv::gfx::vk_wire::WireRenderingAttachment pack_rendering_att(
    const VkRenderingAttachmentInfo& a) noexcept {
    qiv::gfx::vk_wire::WireRenderingAttachment w{};
    w.image_view_id = to_wire_id(a.imageView);
    w.image_layout = static_cast<uint32_t>(a.imageLayout);
    w.resolve_mode = static_cast<uint32_t>(a.resolveMode);
    w.resolve_image_view_id = to_wire_id(a.resolveImageView);
    w.resolve_image_layout = static_cast<uint32_t>(a.resolveImageLayout);
    w.load_op = static_cast<uint32_t>(a.loadOp);
    w.store_op = static_cast<uint32_t>(a.storeOp);
    w.clear_value = pack_clear_value(a.clearValue);
    w.pad0 = 0u;
    return w;
}

template <typename RegT>
[[nodiscard]] inline qiv::gfx::vk_wire::WireBufferImageCopy pack_buf_img_copy(const RegT& r) noexcept {
    return {
        r.bufferOffset,
        r.bufferRowLength,
        r.bufferImageHeight,
        pack_layers(r.imageSubresource),
        pack_offset3d(r.imageOffset),
        pack_extent3d(r.imageExtent),
    };
}

} // namespace

void QivVkCmdRecorder::reset() noexcept {
    stream_.reset(/*reserve_packet_header=*/false);
    inheritance_ = {};
    begin_flags_ = 0u;
    cmd_count_ = 0u;
    recording_ = false;
    ended_ = false;
    ok_ = true;
}

bool QivVkCmdRecorder::begin(
    VkCommandBufferUsageFlags flags,
    const VkCommandBufferInheritanceInfo* pInheritanceInfo) {
    reset();
    begin_flags_ = static_cast<uint32_t>(flags);

    if (pInheritanceInfo != nullptr) {
        inheritance_.present = true;
        inheritance_.render_pass_id = to_wire_id(pInheritanceInfo->renderPass);
        inheritance_.subpass = pInheritanceInfo->subpass;
        inheritance_.framebuffer_id = to_wire_id(pInheritanceInfo->framebuffer);
        inheritance_.occlusion_query_enable =
            (pInheritanceInfo->occlusionQueryEnable == VK_TRUE) ? 1u : 0u;
        inheritance_.query_flags = static_cast<uint32_t>(pInheritanceInfo->queryFlags);
        inheritance_.pipeline_statistics = static_cast<uint32_t>(pInheritanceInfo->pipelineStatistics);

        for (const auto* next = static_cast<const VkBaseInStructure*>(pInheritanceInfo->pNext);
             next != nullptr;
             next = next->pNext) {
            if (next->sType == VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_RENDERING_INFO) {
                const auto* ren =
                    reinterpret_cast<const VkCommandBufferInheritanceRenderingInfo*>(next);
                inheritance_.has_rendering_inh = true;
                inheritance_.rendering_flags = static_cast<uint32_t>(ren->flags);
                inheritance_.view_mask = ren->viewMask;
                inheritance_.color_attachment_formats.clear();
                if (ren->colorAttachmentCount > 0u && ren->pColorAttachmentFormats != nullptr) {
                    inheritance_.color_attachment_formats.reserve(ren->colorAttachmentCount);
                    for (uint32_t i = 0u; i < ren->colorAttachmentCount; ++i) {
                        inheritance_.color_attachment_formats.push_back(
                            static_cast<uint32_t>(ren->pColorAttachmentFormats[i]));
                    }
                }
                inheritance_.depth_attachment_format = static_cast<uint32_t>(ren->depthAttachmentFormat);
                inheritance_.stencil_attachment_format =
                    static_cast<uint32_t>(ren->stencilAttachmentFormat);
                inheritance_.rasterization_samples =
                    (ren->rasterizationSamples != 0u)
                        ? static_cast<uint32_t>(ren->rasterizationSamples)
                        : 1u;
                break;
            }
        }
    }

    recording_ = true;
    ended_ = false;
    ok_ = true;
    return true;
}

bool QivVkCmdRecorder::end() noexcept {
    if (!recording_) {
        ok_ = false;
        return false;
    }
    recording_ = false;
    ended_ = ok_ && stream_.ok();
    return ended_;
}

std::vector<uint8_t> QivVkCmdRecorder::build_blob_packet(
    uint64_t cmd_buf_id,
    uint64_t sync_id) const {
    if (!ended_ || !ok() || cmd_buf_id == 0ULL) {
        return {};
    }
    qiv::gfx::VkWireWriter w;
    if (!w.write_pod<uint64_t>(cmd_buf_id) ||
        !w.write_pod<uint32_t>(begin_flags_) ||
        !w.write_pod<uint32_t>(inheritance_.present ? 1u : 0u)) {
        return {};
    }
    if (inheritance_.present) {
        if (!w.write_pod<uint64_t>(inheritance_.render_pass_id) ||
            !w.write_pod<uint32_t>(inheritance_.subpass) ||
            !w.write_pod<uint64_t>(inheritance_.framebuffer_id) ||
            !w.write_pod<uint32_t>(inheritance_.occlusion_query_enable) ||
            !w.write_pod<uint32_t>(inheritance_.query_flags) ||
            !w.write_pod<uint32_t>(inheritance_.pipeline_statistics) ||
            !w.write_pod<uint8_t>(inheritance_.has_rendering_inh ? 1u : 0u)) {
            return {};
        }
        if (inheritance_.has_rendering_inh) {
            if (!w.write_pod<uint32_t>(inheritance_.rendering_flags) ||
                !w.write_pod<uint32_t>(inheritance_.view_mask) ||
                !w.write_array<uint32_t>(inheritance_.color_attachment_formats) ||
                !w.write_pod<uint32_t>(inheritance_.depth_attachment_format) ||
                !w.write_pod<uint32_t>(inheritance_.stencil_attachment_format) ||
                !w.write_pod<uint32_t>(inheritance_.rasterization_samples)) {
                return {};
            }
        }
    }
    if (!w.write_pod<uint32_t>(cmd_count_) || !w.write_bytes(stream_.bytes())) {
        return {};
    }
    return w.finish_packet(QIV_VK_OP_QIV_CMD_BUFFER_BLOB, sync_id);
}

bool QivVkCmdRecorder::ensure_recording() noexcept {
    if (!recording_ || !ok_) {
        ok_ = false;
        return false;
    }
    return true;
}

void QivVkCmdRecorder::fail() noexcept {
    ok_ = false;
}

uint64_t QivVkCmdRecorder::resolve_cmd_buf(VkCommandBuffer cb) const noexcept {
    if (cb == VK_NULL_HANDLE) {
        return 0ULL;
    }
    if (resolve_cb_ != nullptr) {
        return resolve_cb_(cb);
    }
    return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(cb));
}

bool QivVkCmdRecorder::write_dep_v1_arrays(
    uint32_t memoryBarrierCount,
    const VkMemoryBarrier* pMemoryBarriers,
    uint32_t bufferMemoryBarrierCount,
    const VkBufferMemoryBarrier* pBufferMemoryBarriers,
    uint32_t imageMemoryBarrierCount,
    const VkImageMemoryBarrier* pImageMemoryBarriers) {
    if ((memoryBarrierCount > 0u && pMemoryBarriers == nullptr) ||
        (bufferMemoryBarrierCount > 0u && pBufferMemoryBarriers == nullptr) ||
        (imageMemoryBarrierCount > 0u && pImageMemoryBarriers == nullptr)) {
        fail();
        return false;
    }
    std::vector<qiv::gfx::vk_wire::WireMemoryBarrier> wm;
    wm.reserve(memoryBarrierCount);
    for (uint32_t i = 0u; i < memoryBarrierCount; ++i) {
        wm.push_back({
            static_cast<uint32_t>(pMemoryBarriers[i].srcAccessMask),
            static_cast<uint32_t>(pMemoryBarriers[i].dstAccessMask),
        });
    }
    std::vector<qiv::gfx::vk_wire::WireBufferMemoryBarrier> wb;
    wb.reserve(bufferMemoryBarrierCount);
    for (uint32_t i = 0u; i < bufferMemoryBarrierCount; ++i) {
        const auto& b = pBufferMemoryBarriers[i];
        wb.push_back({
            static_cast<uint32_t>(b.srcAccessMask),
            static_cast<uint32_t>(b.dstAccessMask),
            b.srcQueueFamilyIndex,
            b.dstQueueFamilyIndex,
            to_wire_id(b.buffer),
            b.offset,
            b.size,
        });
    }
    std::vector<qiv::gfx::vk_wire::WireImageMemoryBarrier> wi;
    wi.reserve(imageMemoryBarrierCount);
    for (uint32_t i = 0u; i < imageMemoryBarrierCount; ++i) {
        const auto& im = pImageMemoryBarriers[i];
        wi.push_back({
            static_cast<uint32_t>(im.srcAccessMask),
            static_cast<uint32_t>(im.dstAccessMask),
            static_cast<uint32_t>(im.oldLayout),
            static_cast<uint32_t>(im.newLayout),
            im.srcQueueFamilyIndex,
            im.dstQueueFamilyIndex,
            to_wire_id(im.image),
            pack_range(im.subresourceRange),
            0u,
        });
    }
    if (!stream_.write_array<qiv::gfx::vk_wire::WireMemoryBarrier>(wm) ||
        !stream_.write_array<qiv::gfx::vk_wire::WireBufferMemoryBarrier>(wb) ||
        !stream_.write_array<qiv::gfx::vk_wire::WireImageMemoryBarrier>(wi)) {
        fail();
        return false;
    }
    return true;
}

bool QivVkCmdRecorder::write_dep_v2(const VkDependencyInfo& dep) {
    if ((dep.memoryBarrierCount > 0u && dep.pMemoryBarriers == nullptr) ||
        (dep.bufferMemoryBarrierCount > 0u && dep.pBufferMemoryBarriers == nullptr) ||
        (dep.imageMemoryBarrierCount > 0u && dep.pImageMemoryBarriers == nullptr)) {
        fail();
        return false;
    }
    std::vector<qiv::gfx::vk_wire::WireMemoryBarrier2> wm;
    wm.reserve(dep.memoryBarrierCount);
    for (uint32_t i = 0u; i < dep.memoryBarrierCount; ++i) {
        const auto& m = dep.pMemoryBarriers[i];
        wm.push_back({
            static_cast<uint64_t>(m.srcStageMask),
            static_cast<uint64_t>(m.srcAccessMask),
            static_cast<uint64_t>(m.dstStageMask),
            static_cast<uint64_t>(m.dstAccessMask),
        });
    }
    std::vector<qiv::gfx::vk_wire::WireBufferMemoryBarrier2> wb;
    wb.reserve(dep.bufferMemoryBarrierCount);
    for (uint32_t i = 0u; i < dep.bufferMemoryBarrierCount; ++i) {
        const auto& b = dep.pBufferMemoryBarriers[i];
        wb.push_back({
            static_cast<uint64_t>(b.srcStageMask),
            static_cast<uint64_t>(b.srcAccessMask),
            static_cast<uint64_t>(b.dstStageMask),
            static_cast<uint64_t>(b.dstAccessMask),
            b.srcQueueFamilyIndex,
            b.dstQueueFamilyIndex,
            to_wire_id(b.buffer),
            b.offset,
            b.size,
        });
    }
    std::vector<qiv::gfx::vk_wire::WireImageMemoryBarrier2> wi;
    wi.reserve(dep.imageMemoryBarrierCount);
    for (uint32_t i = 0u; i < dep.imageMemoryBarrierCount; ++i) {
        const auto& im = dep.pImageMemoryBarriers[i];
        wi.push_back({
            static_cast<uint64_t>(im.srcStageMask),
            static_cast<uint64_t>(im.srcAccessMask),
            static_cast<uint64_t>(im.dstStageMask),
            static_cast<uint64_t>(im.dstAccessMask),
            static_cast<uint32_t>(im.oldLayout),
            static_cast<uint32_t>(im.newLayout),
            im.srcQueueFamilyIndex,
            im.dstQueueFamilyIndex,
            to_wire_id(im.image),
            pack_range(im.subresourceRange),
            0u,
        });
    }
    if (!stream_.write_pod<uint32_t>(static_cast<uint32_t>(dep.dependencyFlags)) ||
        !stream_.write_array<qiv::gfx::vk_wire::WireMemoryBarrier2>(wm) ||
        !stream_.write_array<qiv::gfx::vk_wire::WireBufferMemoryBarrier2>(wb) ||
        !stream_.write_array<qiv::gfx::vk_wire::WireImageMemoryBarrier2>(wi)) {
        fail();
        return false;
    }
    return true;
}

void QivVkCmdRecorder::cmd_bind_pipeline(
    VkPipelineBindPoint pipelineBindPoint,
    VkPipeline pipeline) {
    if (!ensure_recording()) {
        return;
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdBindPipeline) ||
        !stream_.write_pod<uint32_t>(static_cast<uint32_t>(pipelineBindPoint)) ||
        !stream_.write_pod<uint64_t>(to_wire_id(pipeline))) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_set_viewport(
    uint32_t firstViewport,
    uint32_t viewportCount,
    const VkViewport* pViewports) {
    if (!ensure_recording() || viewportCount == 0u) {
        return;
    }
    if (pViewports == nullptr) {
        fail();
        return;
    }
    std::vector<qiv::gfx::vk_wire::WireViewport> w_vps;
    w_vps.reserve(viewportCount);
    for (uint32_t i = 0u; i < viewportCount; ++i) {
        w_vps.push_back(pack_viewport(pViewports[i]));
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdSetViewport) ||
        !stream_.write_pod<uint32_t>(firstViewport) ||
        !stream_.write_array<qiv::gfx::vk_wire::WireViewport>(w_vps)) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_set_scissor(
    uint32_t firstScissor,
    uint32_t scissorCount,
    const VkRect2D* pScissors) {
    if (!ensure_recording() || scissorCount == 0u) {
        return;
    }
    if (pScissors == nullptr) {
        fail();
        return;
    }
    std::vector<qiv::gfx::vk_wire::WireRect2D> w_scs;
    w_scs.reserve(scissorCount);
    for (uint32_t i = 0u; i < scissorCount; ++i) {
        w_scs.push_back(pack_rect2d(pScissors[i]));
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdSetScissor) ||
        !stream_.write_pod<uint32_t>(firstScissor) ||
        !stream_.write_array<qiv::gfx::vk_wire::WireRect2D>(w_scs)) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_set_line_width(float lineWidth) {
    if (!ensure_recording()) {
        return;
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdSetLineWidth) ||
        !stream_.write_pod(QivVkPodCmdSetLineWidth{lineWidth})) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_set_depth_bias(
    float depthBiasConstantFactor,
    float depthBiasClamp,
    float depthBiasSlopeFactor) {
    if (!ensure_recording()) {
        return;
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdSetDepthBias) ||
        !stream_.write_pod(QivVkPodCmdSetDepthBias{
            depthBiasConstantFactor, depthBiasClamp, depthBiasSlopeFactor})) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_set_blend_constants(const float blendConstants[4]) {
    if (!ensure_recording()) {
        return;
    }
    if (blendConstants == nullptr) {
        fail();
        return;
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdSetBlendConstants) ||
        !stream_.write_raw(blendConstants, sizeof(float) * 4u)) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_set_depth_bounds(float minDepthBounds, float maxDepthBounds) {
    if (!ensure_recording()) {
        return;
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdSetDepthBounds) ||
        !stream_.write_pod(QivVkPodCmdSetDepthBounds{minDepthBounds, maxDepthBounds})) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_set_stencil_compare_mask(
    VkStencilFaceFlags faceMask,
    uint32_t compareMask) {
    if (!ensure_recording()) {
        return;
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdSetStencilCompareMask) ||
        !stream_.write_pod(QivVkPodCmdSetStencilCompareMask{
            static_cast<uint32_t>(faceMask), compareMask})) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_set_stencil_write_mask(
    VkStencilFaceFlags faceMask,
    uint32_t writeMask) {
    if (!ensure_recording()) {
        return;
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdSetStencilWriteMask) ||
        !stream_.write_pod(QivVkPodCmdSetStencilWriteMask{
            static_cast<uint32_t>(faceMask), writeMask})) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_set_stencil_reference(
    VkStencilFaceFlags faceMask,
    uint32_t reference) {
    if (!ensure_recording()) {
        return;
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdSetStencilReference) ||
        !stream_.write_pod(QivVkPodCmdSetStencilReference{
            static_cast<uint32_t>(faceMask), reference})) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_bind_descriptor_sets(
    VkPipelineBindPoint pipelineBindPoint,
    VkPipelineLayout layout,
    uint32_t firstSet,
    uint32_t descriptorSetCount,
    const VkDescriptorSet* pDescriptorSets,
    uint32_t dynamicOffsetCount,
    const uint32_t* pDynamicOffsets) {
    if (!ensure_recording()) {
        return;
    }
    if ((descriptorSetCount > 0u && pDescriptorSets == nullptr) ||
        (dynamicOffsetCount > 0u && pDynamicOffsets == nullptr)) {
        fail();
        return;
    }
    std::vector<uint64_t> set_ids;
    set_ids.reserve(descriptorSetCount);
    for (uint32_t i = 0u; i < descriptorSetCount; ++i) {
        set_ids.push_back(to_wire_id(pDescriptorSets[i]));
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdBindDescriptorSets) ||
        !stream_.write_pod<uint32_t>(static_cast<uint32_t>(pipelineBindPoint)) ||
        !stream_.write_pod<uint64_t>(to_wire_id(layout)) ||
        !stream_.write_pod<uint32_t>(firstSet) ||
        !stream_.write_array<uint64_t>(set_ids) ||
        !stream_.write_array<uint32_t>(pDynamicOffsets, dynamicOffsetCount)) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_bind_index_buffer(
    VkBuffer buffer,
    VkDeviceSize offset,
    VkIndexType indexType) {
    if (!ensure_recording()) {
        return;
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdBindIndexBuffer) ||
        !stream_.write_pod(QivVkPodCmdBindIndexBuffer{
            to_wire_id(buffer), offset, static_cast<uint32_t>(indexType), 0u})) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_bind_vertex_buffers(
    uint32_t firstBinding,
    uint32_t bindingCount,
    const VkBuffer* pBuffers,
    const VkDeviceSize* pOffsets) {
    if (!ensure_recording() || bindingCount == 0u) {
        return;
    }
    if (pBuffers == nullptr || pOffsets == nullptr) {
        fail();
        return;
    }
    std::vector<uint64_t> buf_ids;
    std::vector<uint64_t> offs;
    buf_ids.reserve(bindingCount);
    offs.reserve(bindingCount);
    for (uint32_t i = 0u; i < bindingCount; ++i) {
        buf_ids.push_back(to_wire_id(pBuffers[i]));
        offs.push_back(static_cast<uint64_t>(pOffsets[i]));
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdBindVertexBuffers) ||
        !stream_.write_pod<uint32_t>(firstBinding) ||
        !stream_.write_array<uint64_t>(buf_ids) ||
        !stream_.write_array<uint64_t>(offs)) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_draw(
    uint32_t vertexCount,
    uint32_t instanceCount,
    uint32_t firstVertex,
    uint32_t firstInstance) {
    if (!ensure_recording()) {
        return;
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdDraw) ||
        !stream_.write_pod(QivVkPodCmdDraw{vertexCount, instanceCount, firstVertex, firstInstance})) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_draw_indexed(
    uint32_t indexCount,
    uint32_t instanceCount,
    uint32_t firstIndex,
    int32_t vertexOffset,
    uint32_t firstInstance) {
    if (!ensure_recording()) {
        return;
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdDrawIndexed) ||
        !stream_.write_pod(QivVkPodCmdDrawIndexed{
            indexCount, instanceCount, firstIndex, vertexOffset, firstInstance})) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_draw_indirect(
    VkBuffer buffer,
    VkDeviceSize offset,
    uint32_t drawCount,
    uint32_t stride) {
    if (!ensure_recording()) {
        return;
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdDrawIndirect) ||
        !stream_.write_pod(QivVkPodCmdDrawIndirect{to_wire_id(buffer), offset, drawCount, stride})) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_draw_indexed_indirect(
    VkBuffer buffer,
    VkDeviceSize offset,
    uint32_t drawCount,
    uint32_t stride) {
    if (!ensure_recording()) {
        return;
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdDrawIndexedIndirect) ||
        !stream_.write_pod(QivVkPodCmdDrawIndexedIndirect{
            to_wire_id(buffer), offset, drawCount, stride})) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_dispatch(
    uint32_t groupCountX,
    uint32_t groupCountY,
    uint32_t groupCountZ) {
    if (!ensure_recording()) {
        return;
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdDispatch) ||
        !stream_.write_pod(QivVkPodCmdDispatch{groupCountX, groupCountY, groupCountZ})) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_dispatch_indirect(VkBuffer buffer, VkDeviceSize offset) {
    if (!ensure_recording()) {
        return;
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdDispatchIndirect) ||
        !stream_.write_pod(QivVkPodCmdDispatchIndirect{to_wire_id(buffer), offset})) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_copy_buffer(
    VkBuffer srcBuffer,
    VkBuffer dstBuffer,
    uint32_t regionCount,
    const VkBufferCopy* pRegions) {
    if (!ensure_recording() || regionCount == 0u) {
        return;
    }
    if (pRegions == nullptr) {
        fail();
        return;
    }
    std::vector<qiv::gfx::vk_wire::WireBufferCopy> regs;
    regs.reserve(regionCount);
    for (uint32_t i = 0u; i < regionCount; ++i) {
        regs.push_back({pRegions[i].srcOffset, pRegions[i].dstOffset, pRegions[i].size});
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdCopyBuffer) ||
        !stream_.write_pod<uint64_t>(to_wire_id(srcBuffer)) ||
        !stream_.write_pod<uint64_t>(to_wire_id(dstBuffer)) ||
        !stream_.write_array<qiv::gfx::vk_wire::WireBufferCopy>(regs)) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_copy_image(
    VkImage srcImage,
    VkImageLayout srcImageLayout,
    VkImage dstImage,
    VkImageLayout dstImageLayout,
    uint32_t regionCount,
    const VkImageCopy* pRegions) {
    if (!ensure_recording() || regionCount == 0u) {
        return;
    }
    if (pRegions == nullptr) {
        fail();
        return;
    }
    std::vector<qiv::gfx::vk_wire::WireImageCopy> regs;
    regs.reserve(regionCount);
    for (uint32_t i = 0u; i < regionCount; ++i) {
        const auto& r = pRegions[i];
        regs.push_back({
            pack_layers(r.srcSubresource),
            pack_offset3d(r.srcOffset),
            pack_layers(r.dstSubresource),
            pack_offset3d(r.dstOffset),
            pack_extent3d(r.extent),
        });
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdCopyImage) ||
        !stream_.write_pod<uint64_t>(to_wire_id(srcImage)) ||
        !stream_.write_pod<uint32_t>(static_cast<uint32_t>(srcImageLayout)) ||
        !stream_.write_pod<uint64_t>(to_wire_id(dstImage)) ||
        !stream_.write_pod<uint32_t>(static_cast<uint32_t>(dstImageLayout)) ||
        !stream_.write_array<qiv::gfx::vk_wire::WireImageCopy>(regs)) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_blit_image(
    VkImage srcImage,
    VkImageLayout srcImageLayout,
    VkImage dstImage,
    VkImageLayout dstImageLayout,
    uint32_t regionCount,
    const VkImageBlit* pRegions,
    VkFilter filter) {
    if (!ensure_recording() || regionCount == 0u) {
        return;
    }
    if (pRegions == nullptr) {
        fail();
        return;
    }
    std::vector<qiv::gfx::vk_wire::WireImageBlit> regs;
    regs.reserve(regionCount);
    for (uint32_t i = 0u; i < regionCount; ++i) {
        const auto& r = pRegions[i];
        regs.push_back({
            pack_layers(r.srcSubresource),
            {pack_offset3d(r.srcOffsets[0]), pack_offset3d(r.srcOffsets[1])},
            pack_layers(r.dstSubresource),
            {pack_offset3d(r.dstOffsets[0]), pack_offset3d(r.dstOffsets[1])},
        });
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdBlitImage) ||
        !stream_.write_pod<uint64_t>(to_wire_id(srcImage)) ||
        !stream_.write_pod<uint32_t>(static_cast<uint32_t>(srcImageLayout)) ||
        !stream_.write_pod<uint64_t>(to_wire_id(dstImage)) ||
        !stream_.write_pod<uint32_t>(static_cast<uint32_t>(dstImageLayout)) ||
        !stream_.write_array<qiv::gfx::vk_wire::WireImageBlit>(regs) ||
        !stream_.write_pod<uint32_t>(static_cast<uint32_t>(filter))) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_copy_buffer_to_image(
    VkBuffer srcBuffer,
    VkImage dstImage,
    VkImageLayout dstImageLayout,
    uint32_t regionCount,
    const VkBufferImageCopy* pRegions) {
    if (!ensure_recording() || regionCount == 0u) {
        return;
    }
    if (pRegions == nullptr) {
        fail();
        return;
    }
    std::vector<qiv::gfx::vk_wire::WireBufferImageCopy> regs;
    regs.reserve(regionCount);
    for (uint32_t i = 0u; i < regionCount; ++i) {
        regs.push_back(pack_buf_img_copy(pRegions[i]));
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdCopyBufferToImage) ||
        !stream_.write_pod<uint64_t>(to_wire_id(srcBuffer)) ||
        !stream_.write_pod<uint64_t>(to_wire_id(dstImage)) ||
        !stream_.write_pod<uint32_t>(static_cast<uint32_t>(dstImageLayout)) ||
        !stream_.write_array<qiv::gfx::vk_wire::WireBufferImageCopy>(regs)) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_copy_image_to_buffer(
    VkImage srcImage,
    VkImageLayout srcImageLayout,
    VkBuffer dstBuffer,
    uint32_t regionCount,
    const VkBufferImageCopy* pRegions) {
    if (!ensure_recording() || regionCount == 0u) {
        return;
    }
    if (pRegions == nullptr) {
        fail();
        return;
    }
    std::vector<qiv::gfx::vk_wire::WireBufferImageCopy> regs;
    regs.reserve(regionCount);
    for (uint32_t i = 0u; i < regionCount; ++i) {
        regs.push_back(pack_buf_img_copy(pRegions[i]));
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdCopyImageToBuffer) ||
        !stream_.write_pod<uint64_t>(to_wire_id(srcImage)) ||
        !stream_.write_pod<uint32_t>(static_cast<uint32_t>(srcImageLayout)) ||
        !stream_.write_pod<uint64_t>(to_wire_id(dstBuffer)) ||
        !stream_.write_array<qiv::gfx::vk_wire::WireBufferImageCopy>(regs)) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_update_buffer(
    VkBuffer dstBuffer,
    VkDeviceSize dstOffset,
    VkDeviceSize dataSize,
    const void* pData) {
    if (!ensure_recording() || dataSize == 0ULL) {
        return;
    }
    if (pData == nullptr || dataSize > 65536ULL) {
        fail();
        return;
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdUpdateBuffer) ||
        !stream_.write_pod<uint64_t>(to_wire_id(dstBuffer)) ||
        !stream_.write_pod<uint64_t>(dstOffset) ||
        !stream_.write_bytes(pData, static_cast<size_t>(dataSize))) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_fill_buffer(
    VkBuffer dstBuffer,
    VkDeviceSize dstOffset,
    VkDeviceSize size,
    uint32_t data) {
    if (!ensure_recording()) {
        return;
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdFillBuffer) ||
        !stream_.write_pod(QivVkPodCmdFillBuffer{to_wire_id(dstBuffer), dstOffset, size, data, 0u})) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_clear_color_image(
    VkImage image,
    VkImageLayout imageLayout,
    const VkClearColorValue* pColor,
    uint32_t rangeCount,
    const VkImageSubresourceRange* pRanges) {
    if (!ensure_recording() || rangeCount == 0u) {
        return;
    }
    if (pColor == nullptr || pRanges == nullptr) {
        fail();
        return;
    }
    qiv::gfx::vk_wire::WireClearValue cv{};
    std::memcpy(cv.words, pColor, sizeof(cv.words));
    std::vector<qiv::gfx::vk_wire::WireImageSubresourceRange> ranges;
    ranges.reserve(rangeCount);
    for (uint32_t i = 0u; i < rangeCount; ++i) {
        ranges.push_back(pack_range(pRanges[i]));
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdClearColorImage) ||
        !stream_.write_pod<uint64_t>(to_wire_id(image)) ||
        !stream_.write_pod<uint32_t>(static_cast<uint32_t>(imageLayout)) ||
        !stream_.write_pod(cv) ||
        !stream_.write_array<qiv::gfx::vk_wire::WireImageSubresourceRange>(ranges)) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_clear_depth_stencil_image(
    VkImage image,
    VkImageLayout imageLayout,
    const VkClearDepthStencilValue* pDepthStencil,
    uint32_t rangeCount,
    const VkImageSubresourceRange* pRanges) {
    if (!ensure_recording() || rangeCount == 0u) {
        return;
    }
    if (pDepthStencil == nullptr || pRanges == nullptr) {
        fail();
        return;
    }
    std::vector<qiv::gfx::vk_wire::WireImageSubresourceRange> ranges;
    ranges.reserve(rangeCount);
    for (uint32_t i = 0u; i < rangeCount; ++i) {
        ranges.push_back(pack_range(pRanges[i]));
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdClearDepthStencilImage) ||
        !stream_.write_pod<uint64_t>(to_wire_id(image)) ||
        !stream_.write_pod<uint32_t>(static_cast<uint32_t>(imageLayout)) ||
        !stream_.write_pod<float>(pDepthStencil->depth) ||
        !stream_.write_pod<uint32_t>(pDepthStencil->stencil) ||
        !stream_.write_array<qiv::gfx::vk_wire::WireImageSubresourceRange>(ranges)) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_clear_attachments(
    uint32_t attachmentCount,
    const VkClearAttachment* pAttachments,
    uint32_t rectCount,
    const VkClearRect* pRects) {
    if (!ensure_recording() || attachmentCount == 0u || rectCount == 0u) {
        return;
    }
    if (pAttachments == nullptr || pRects == nullptr) {
        fail();
        return;
    }
    std::vector<qiv::gfx::vk_wire::WireClearAttachment> w_atts;
    w_atts.reserve(attachmentCount);
    for (uint32_t i = 0u; i < attachmentCount; ++i) {
        w_atts.push_back({
            static_cast<uint32_t>(pAttachments[i].aspectMask),
            pAttachments[i].colorAttachment,
            pack_clear_value(pAttachments[i].clearValue),
        });
    }
    std::vector<qiv::gfx::vk_wire::WireClearRect> w_rects;
    w_rects.reserve(rectCount);
    for (uint32_t i = 0u; i < rectCount; ++i) {
        w_rects.push_back({
            pack_rect2d(pRects[i].rect),
            pRects[i].baseArrayLayer,
            pRects[i].layerCount,
        });
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdClearAttachments) ||
        !stream_.write_array<qiv::gfx::vk_wire::WireClearAttachment>(w_atts) ||
        !stream_.write_array<qiv::gfx::vk_wire::WireClearRect>(w_rects)) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_resolve_image(
    VkImage srcImage,
    VkImageLayout srcImageLayout,
    VkImage dstImage,
    VkImageLayout dstImageLayout,
    uint32_t regionCount,
    const VkImageResolve* pRegions) {
    if (!ensure_recording() || regionCount == 0u) {
        return;
    }
    if (pRegions == nullptr) {
        fail();
        return;
    }
    std::vector<qiv::gfx::vk_wire::WireImageResolve> regs;
    regs.reserve(regionCount);
    for (uint32_t i = 0u; i < regionCount; ++i) {
        const auto& r = pRegions[i];
        regs.push_back({
            pack_layers(r.srcSubresource),
            pack_offset3d(r.srcOffset),
            pack_layers(r.dstSubresource),
            pack_offset3d(r.dstOffset),
            pack_extent3d(r.extent),
        });
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdResolveImage) ||
        !stream_.write_pod<uint64_t>(to_wire_id(srcImage)) ||
        !stream_.write_pod<uint32_t>(static_cast<uint32_t>(srcImageLayout)) ||
        !stream_.write_pod<uint64_t>(to_wire_id(dstImage)) ||
        !stream_.write_pod<uint32_t>(static_cast<uint32_t>(dstImageLayout)) ||
        !stream_.write_array<qiv::gfx::vk_wire::WireImageResolve>(regs)) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_set_event(VkEvent event, VkPipelineStageFlags stageMask) {
    if (!ensure_recording()) {
        return;
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdSetEvent) ||
        !stream_.write_pod<uint64_t>(to_wire_id(event)) ||
        !stream_.write_pod<uint32_t>(static_cast<uint32_t>(stageMask))) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_reset_event(VkEvent event, VkPipelineStageFlags stageMask) {
    if (!ensure_recording()) {
        return;
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdResetEvent) ||
        !stream_.write_pod<uint64_t>(to_wire_id(event)) ||
        !stream_.write_pod<uint32_t>(static_cast<uint32_t>(stageMask))) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_wait_events(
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
    if (!ensure_recording() || eventCount == 0u) {
        return;
    }
    if (pEvents == nullptr) {
        fail();
        return;
    }
    std::vector<uint64_t> ev_ids;
    ev_ids.reserve(eventCount);
    for (uint32_t i = 0u; i < eventCount; ++i) {
        ev_ids.push_back(to_wire_id(pEvents[i]));
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdWaitEvents) ||
        !stream_.write_array<uint64_t>(ev_ids) ||
        !stream_.write_pod<uint32_t>(static_cast<uint32_t>(srcStageMask)) ||
        !stream_.write_pod<uint32_t>(static_cast<uint32_t>(dstStageMask)) ||
        !write_dep_v1_arrays(
            memoryBarrierCount, pMemoryBarriers,
            bufferMemoryBarrierCount, pBufferMemoryBarriers,
            imageMemoryBarrierCount, pImageMemoryBarriers)) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_pipeline_barrier(
    VkPipelineStageFlags srcStageMask,
    VkPipelineStageFlags dstStageMask,
    VkDependencyFlags dependencyFlags,
    uint32_t memoryBarrierCount,
    const VkMemoryBarrier* pMemoryBarriers,
    uint32_t bufferMemoryBarrierCount,
    const VkBufferMemoryBarrier* pBufferMemoryBarriers,
    uint32_t imageMemoryBarrierCount,
    const VkImageMemoryBarrier* pImageMemoryBarriers) {
    if (!ensure_recording()) {
        return;
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdPipelineBarrier) ||
        !stream_.write_pod<uint32_t>(static_cast<uint32_t>(srcStageMask)) ||
        !stream_.write_pod<uint32_t>(static_cast<uint32_t>(dstStageMask)) ||
        !stream_.write_pod<uint32_t>(static_cast<uint32_t>(dependencyFlags)) ||
        !write_dep_v1_arrays(
            memoryBarrierCount, pMemoryBarriers,
            bufferMemoryBarrierCount, pBufferMemoryBarriers,
            imageMemoryBarrierCount, pImageMemoryBarriers)) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_begin_query(
    VkQueryPool queryPool,
    uint32_t query,
    VkQueryControlFlags flags) {
    if (!ensure_recording()) {
        return;
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdBeginQuery) ||
        !stream_.write_pod(QivVkPodCmdBeginQuery{
            to_wire_id(queryPool), query, static_cast<uint32_t>(flags)})) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_end_query(VkQueryPool queryPool, uint32_t query) {
    if (!ensure_recording()) {
        return;
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdEndQuery) ||
        !stream_.write_pod(QivVkPodCmdEndQuery{to_wire_id(queryPool), query, 0u})) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_reset_query_pool(
    VkQueryPool queryPool,
    uint32_t firstQuery,
    uint32_t queryCount) {
    if (!ensure_recording()) {
        return;
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdResetQueryPool) ||
        !stream_.write_pod(QivVkPodCmdResetQueryPool{
            to_wire_id(queryPool), firstQuery, queryCount})) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_write_timestamp(
    VkPipelineStageFlagBits pipelineStage,
    VkQueryPool queryPool,
    uint32_t query) {
    if (!ensure_recording()) {
        return;
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdWriteTimestamp) ||
        !stream_.write_pod(QivVkPodCmdWriteTimestamp{
            static_cast<uint32_t>(pipelineStage), 0u, to_wire_id(queryPool), query, 0u})) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_copy_query_pool_results(
    VkQueryPool queryPool,
    uint32_t firstQuery,
    uint32_t queryCount,
    VkBuffer dstBuffer,
    VkDeviceSize dstOffset,
    VkDeviceSize stride,
    VkQueryResultFlags flags) {
    if (!ensure_recording()) {
        return;
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdCopyQueryPoolResults) ||
        !stream_.write_pod<uint64_t>(to_wire_id(queryPool)) ||
        !stream_.write_pod<uint32_t>(firstQuery) ||
        !stream_.write_pod<uint32_t>(queryCount) ||
        !stream_.write_pod<uint64_t>(to_wire_id(dstBuffer)) ||
        !stream_.write_pod<uint64_t>(dstOffset) ||
        !stream_.write_pod<uint64_t>(stride) ||
        !stream_.write_pod<uint32_t>(static_cast<uint32_t>(flags))) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_push_constants(
    VkPipelineLayout layout,
    VkShaderStageFlags stageFlags,
    uint32_t offset,
    uint32_t size,
    const void* pValues) {
    if (!ensure_recording() || size == 0u) {
        return;
    }
    if (pValues == nullptr || size > 65536u) {
        fail();
        return;
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdPushConstants) ||
        !stream_.write_pod<uint64_t>(to_wire_id(layout)) ||
        !stream_.write_pod<uint32_t>(static_cast<uint32_t>(stageFlags)) ||
        !stream_.write_pod<uint32_t>(offset) ||
        !stream_.write_bytes(pValues, size)) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_begin_render_pass(
    const VkRenderPassBeginInfo* pRenderPassBegin,
    VkSubpassContents contents) {
    if (!ensure_recording()) {
        return;
    }
    if (pRenderPassBegin == nullptr ||
        (pRenderPassBegin->clearValueCount > 0u && pRenderPassBegin->pClearValues == nullptr)) {
        fail();
        return;
    }
    std::vector<uint64_t> imageless_views;
    for (const auto* next = static_cast<const VkBaseInStructure*>(pRenderPassBegin->pNext);
         next != nullptr;
         next = next->pNext) {
        if (next->sType == VK_STRUCTURE_TYPE_RENDER_PASS_ATTACHMENT_BEGIN_INFO) {
            const auto* att_bi = reinterpret_cast<const VkRenderPassAttachmentBeginInfo*>(next);
            if (att_bi->attachmentCount > 0u && att_bi->pAttachments == nullptr) {
                fail();
                return;
            }
            imageless_views.reserve(att_bi->attachmentCount);
            for (uint32_t i = 0u; i < att_bi->attachmentCount; ++i) {
                imageless_views.push_back(to_wire_id(att_bi->pAttachments[i]));
            }
            break;
        }
    }

    std::vector<qiv::gfx::vk_wire::WireClearValue> w_clears;
    w_clears.reserve(pRenderPassBegin->clearValueCount);
    for (uint32_t i = 0u; i < pRenderPassBegin->clearValueCount; ++i) {
        w_clears.push_back(pack_clear_value(pRenderPassBegin->pClearValues[i]));
    }
    const bool use_v2 = !imageless_views.empty();
    if (!stream_.write_pod<uint32_t>(
            use_v2 ? QIV_VK_OP_vkCmdBeginRenderPass2 : QIV_VK_OP_vkCmdBeginRenderPass) ||
        !stream_.write_pod<uint64_t>(to_wire_id(pRenderPassBegin->renderPass)) ||
        !stream_.write_pod<uint64_t>(to_wire_id(pRenderPassBegin->framebuffer)) ||
        !stream_.write_pod(pack_rect2d(pRenderPassBegin->renderArea)) ||
        !stream_.write_pod<uint32_t>(static_cast<uint32_t>(contents)) ||
        !stream_.write_array<qiv::gfx::vk_wire::WireClearValue>(w_clears)) {
        fail();
        return;
    }
    if (use_v2 && !stream_.write_array<uint64_t>(imageless_views)) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_next_subpass(VkSubpassContents contents) {
    if (!ensure_recording()) {
        return;
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdNextSubpass) ||
        !stream_.write_pod<uint32_t>(static_cast<uint32_t>(contents))) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_end_render_pass() {
    if (!ensure_recording()) {
        return;
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdEndRenderPass)) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_execute_commands(
    uint32_t commandBufferCount,
    const VkCommandBuffer* pCommandBuffers) {
    if (!ensure_recording() || commandBufferCount == 0u) {
        return;
    }
    if (pCommandBuffers == nullptr) {
        fail();
        return;
    }
    std::vector<uint64_t> sec_ids;
    sec_ids.reserve(commandBufferCount);
    for (uint32_t i = 0u; i < commandBufferCount; ++i) {
        sec_ids.push_back(resolve_cmd_buf(pCommandBuffers[i]));
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdExecuteCommands) ||
        !stream_.write_array<uint64_t>(sec_ids)) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_set_device_mask(uint32_t deviceMask) {
    if (!ensure_recording()) {
        return;
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdSetDeviceMask) ||
        !stream_.write_pod<uint32_t>(deviceMask)) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_dispatch_base(
    uint32_t baseGroupX,
    uint32_t baseGroupY,
    uint32_t baseGroupZ,
    uint32_t groupCountX,
    uint32_t groupCountY,
    uint32_t groupCountZ) {
    if (!ensure_recording()) {
        return;
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdDispatchBase) ||
        !stream_.write_pod<uint32_t>(baseGroupX) ||
        !stream_.write_pod<uint32_t>(baseGroupY) ||
        !stream_.write_pod<uint32_t>(baseGroupZ) ||
        !stream_.write_pod<uint32_t>(groupCountX) ||
        !stream_.write_pod<uint32_t>(groupCountY) ||
        !stream_.write_pod<uint32_t>(groupCountZ)) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_draw_indirect_count(
    VkBuffer buffer,
    VkDeviceSize offset,
    VkBuffer countBuffer,
    VkDeviceSize countBufferOffset,
    uint32_t maxDrawCount,
    uint32_t stride) {
    if (!ensure_recording()) {
        return;
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdDrawIndirectCount) ||
        !stream_.write_pod(QivVkPodCmdDrawIndirectCount{
            to_wire_id(buffer),
            offset,
            to_wire_id(countBuffer),
            countBufferOffset,
            maxDrawCount,
            stride,
        })) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_draw_indexed_indirect_count(
    VkBuffer buffer,
    VkDeviceSize offset,
    VkBuffer countBuffer,
    VkDeviceSize countBufferOffset,
    uint32_t maxDrawCount,
    uint32_t stride) {
    if (!ensure_recording()) {
        return;
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdDrawIndexedIndirectCount) ||
        !stream_.write_pod(QivVkPodCmdDrawIndexedIndirectCount{
            to_wire_id(buffer),
            offset,
            to_wire_id(countBuffer),
            countBufferOffset,
            maxDrawCount,
            stride,
        })) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_begin_render_pass2(
    const VkRenderPassBeginInfo* pRenderPassBegin,
    const VkSubpassBeginInfo* pSubpassBeginInfo) {
    if (!ensure_recording()) {
        return;
    }
    if (pRenderPassBegin == nullptr || pSubpassBeginInfo == nullptr ||
        (pRenderPassBegin->clearValueCount > 0u && pRenderPassBegin->pClearValues == nullptr)) {
        fail();
        return;
    }
    std::vector<uint64_t> imageless_views;
    for (const auto* next = static_cast<const VkBaseInStructure*>(pRenderPassBegin->pNext);
         next != nullptr;
         next = next->pNext) {
        if (next->sType == VK_STRUCTURE_TYPE_RENDER_PASS_ATTACHMENT_BEGIN_INFO) {
            const auto* att_bi = reinterpret_cast<const VkRenderPassAttachmentBeginInfo*>(next);
            if (att_bi->attachmentCount > 0u && att_bi->pAttachments == nullptr) {
                fail();
                return;
            }
            imageless_views.reserve(att_bi->attachmentCount);
            for (uint32_t i = 0u; i < att_bi->attachmentCount; ++i) {
                imageless_views.push_back(to_wire_id(att_bi->pAttachments[i]));
            }
            break;
        }
    }
    std::vector<qiv::gfx::vk_wire::WireClearValue> w_clears;
    w_clears.reserve(pRenderPassBegin->clearValueCount);
    for (uint32_t i = 0u; i < pRenderPassBegin->clearValueCount; ++i) {
        w_clears.push_back(pack_clear_value(pRenderPassBegin->pClearValues[i]));
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdBeginRenderPass2) ||
        !stream_.write_pod<uint64_t>(to_wire_id(pRenderPassBegin->renderPass)) ||
        !stream_.write_pod<uint64_t>(to_wire_id(pRenderPassBegin->framebuffer)) ||
        !stream_.write_pod(pack_rect2d(pRenderPassBegin->renderArea)) ||
        !stream_.write_pod<uint32_t>(static_cast<uint32_t>(pSubpassBeginInfo->contents)) ||
        !stream_.write_array<qiv::gfx::vk_wire::WireClearValue>(w_clears) ||
        !stream_.write_array<uint64_t>(imageless_views)) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_next_subpass2(
    const VkSubpassBeginInfo* pSubpassBeginInfo,
    const VkSubpassEndInfo* /*pSubpassEndInfo*/) {
    if (!ensure_recording()) {
        return;
    }
    if (pSubpassBeginInfo == nullptr) {
        fail();
        return;
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdNextSubpass2) ||
        !stream_.write_pod<uint32_t>(static_cast<uint32_t>(pSubpassBeginInfo->contents))) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_end_render_pass2(const VkSubpassEndInfo* /*pSubpassEndInfo*/) {
    if (!ensure_recording()) {
        return;
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdEndRenderPass2)) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_pipeline_barrier2(const VkDependencyInfo* pDependencyInfo) {
    if (!ensure_recording()) {
        return;
    }
    if (pDependencyInfo == nullptr) {
        fail();
        return;
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdPipelineBarrier2) ||
        !write_dep_v2(*pDependencyInfo)) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_set_event2(VkEvent event, const VkDependencyInfo* pDependencyInfo) {
    if (!ensure_recording()) {
        return;
    }
    if (pDependencyInfo == nullptr) {
        fail();
        return;
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdSetEvent2) ||
        !stream_.write_pod<uint64_t>(to_wire_id(event)) ||
        !write_dep_v2(*pDependencyInfo)) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_reset_event2(VkEvent event, VkPipelineStageFlags2 stageMask) {
    if (!ensure_recording()) {
        return;
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdResetEvent2) ||
        !stream_.write_pod<uint64_t>(to_wire_id(event)) ||
        !stream_.write_pod<uint64_t>(static_cast<uint64_t>(stageMask))) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_wait_events2(
    uint32_t eventCount,
    const VkEvent* pEvents,
    const VkDependencyInfo* pDependencyInfos) {
    if (!ensure_recording() || eventCount == 0u) {
        return;
    }
    if (pEvents == nullptr || pDependencyInfos == nullptr) {
        fail();
        return;
    }
    std::vector<uint64_t> ev_ids;
    ev_ids.reserve(eventCount);
    for (uint32_t i = 0u; i < eventCount; ++i) {
        ev_ids.push_back(to_wire_id(pEvents[i]));
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdWaitEvents2) ||
        !stream_.write_array<uint64_t>(ev_ids)) {
        fail();
        return;
    }
    for (uint32_t i = 0u; i < eventCount; ++i) {
        if (!write_dep_v2(pDependencyInfos[i])) {
            return;
        }
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_write_timestamp2(
    VkPipelineStageFlags2 stage,
    VkQueryPool queryPool,
    uint32_t query) {
    if (!ensure_recording()) {
        return;
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdWriteTimestamp2) ||
        !stream_.write_pod<uint64_t>(static_cast<uint64_t>(stage)) ||
        !stream_.write_pod<uint64_t>(to_wire_id(queryPool)) ||
        !stream_.write_pod<uint32_t>(query)) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_copy_buffer2(const VkCopyBufferInfo2* pCopyBufferInfo) {
    if (!ensure_recording()) {
        return;
    }
    if (pCopyBufferInfo == nullptr) {
        fail();
        return;
    }
    if (pCopyBufferInfo->regionCount == 0u) {
        return;
    }
    if (pCopyBufferInfo->pRegions == nullptr) {
        fail();
        return;
    }
    std::vector<qiv::gfx::vk_wire::WireBufferCopy> regs;
    regs.reserve(pCopyBufferInfo->regionCount);
    for (uint32_t i = 0u; i < pCopyBufferInfo->regionCount; ++i) {
        const auto& r = pCopyBufferInfo->pRegions[i];
        regs.push_back({r.srcOffset, r.dstOffset, r.size});
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdCopyBuffer2) ||
        !stream_.write_pod<uint64_t>(to_wire_id(pCopyBufferInfo->srcBuffer)) ||
        !stream_.write_pod<uint64_t>(to_wire_id(pCopyBufferInfo->dstBuffer)) ||
        !stream_.write_array<qiv::gfx::vk_wire::WireBufferCopy>(regs)) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_copy_image2(const VkCopyImageInfo2* pCopyImageInfo) {
    if (!ensure_recording()) {
        return;
    }
    if (pCopyImageInfo == nullptr) {
        fail();
        return;
    }
    if (pCopyImageInfo->regionCount == 0u) {
        return;
    }
    if (pCopyImageInfo->pRegions == nullptr) {
        fail();
        return;
    }
    std::vector<qiv::gfx::vk_wire::WireImageCopy> regs;
    regs.reserve(pCopyImageInfo->regionCount);
    for (uint32_t i = 0u; i < pCopyImageInfo->regionCount; ++i) {
        const auto& r = pCopyImageInfo->pRegions[i];
        regs.push_back({
            pack_layers(r.srcSubresource),
            pack_offset3d(r.srcOffset),
            pack_layers(r.dstSubresource),
            pack_offset3d(r.dstOffset),
            pack_extent3d(r.extent),
        });
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdCopyImage2) ||
        !stream_.write_pod<uint64_t>(to_wire_id(pCopyImageInfo->srcImage)) ||
        !stream_.write_pod<uint32_t>(static_cast<uint32_t>(pCopyImageInfo->srcImageLayout)) ||
        !stream_.write_pod<uint64_t>(to_wire_id(pCopyImageInfo->dstImage)) ||
        !stream_.write_pod<uint32_t>(static_cast<uint32_t>(pCopyImageInfo->dstImageLayout)) ||
        !stream_.write_array<qiv::gfx::vk_wire::WireImageCopy>(regs)) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_copy_buffer_to_image2(
    const VkCopyBufferToImageInfo2* pCopyBufferToImageInfo) {
    if (!ensure_recording()) {
        return;
    }
    if (pCopyBufferToImageInfo == nullptr) {
        fail();
        return;
    }
    if (pCopyBufferToImageInfo->regionCount == 0u) {
        return;
    }
    if (pCopyBufferToImageInfo->pRegions == nullptr) {
        fail();
        return;
    }
    std::vector<qiv::gfx::vk_wire::WireBufferImageCopy> regs;
    regs.reserve(pCopyBufferToImageInfo->regionCount);
    for (uint32_t i = 0u; i < pCopyBufferToImageInfo->regionCount; ++i) {
        regs.push_back(pack_buf_img_copy(pCopyBufferToImageInfo->pRegions[i]));
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdCopyBufferToImage2) ||
        !stream_.write_pod<uint64_t>(to_wire_id(pCopyBufferToImageInfo->srcBuffer)) ||
        !stream_.write_pod<uint64_t>(to_wire_id(pCopyBufferToImageInfo->dstImage)) ||
        !stream_.write_pod<uint32_t>(static_cast<uint32_t>(pCopyBufferToImageInfo->dstImageLayout)) ||
        !stream_.write_array<qiv::gfx::vk_wire::WireBufferImageCopy>(regs)) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_copy_image_to_buffer2(
    const VkCopyImageToBufferInfo2* pCopyImageToBufferInfo) {
    if (!ensure_recording()) {
        return;
    }
    if (pCopyImageToBufferInfo == nullptr) {
        fail();
        return;
    }
    if (pCopyImageToBufferInfo->regionCount == 0u) {
        return;
    }
    if (pCopyImageToBufferInfo->pRegions == nullptr) {
        fail();
        return;
    }
    std::vector<qiv::gfx::vk_wire::WireBufferImageCopy> regs;
    regs.reserve(pCopyImageToBufferInfo->regionCount);
    for (uint32_t i = 0u; i < pCopyImageToBufferInfo->regionCount; ++i) {
        regs.push_back(pack_buf_img_copy(pCopyImageToBufferInfo->pRegions[i]));
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdCopyImageToBuffer2) ||
        !stream_.write_pod<uint64_t>(to_wire_id(pCopyImageToBufferInfo->srcImage)) ||
        !stream_.write_pod<uint32_t>(static_cast<uint32_t>(pCopyImageToBufferInfo->srcImageLayout)) ||
        !stream_.write_pod<uint64_t>(to_wire_id(pCopyImageToBufferInfo->dstBuffer)) ||
        !stream_.write_array<qiv::gfx::vk_wire::WireBufferImageCopy>(regs)) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_blit_image2(const VkBlitImageInfo2* pBlitImageInfo) {
    if (!ensure_recording()) {
        return;
    }
    if (pBlitImageInfo == nullptr) {
        fail();
        return;
    }
    if (pBlitImageInfo->regionCount == 0u) {
        return;
    }
    if (pBlitImageInfo->pRegions == nullptr) {
        fail();
        return;
    }
    std::vector<qiv::gfx::vk_wire::WireImageBlit> regs;
    regs.reserve(pBlitImageInfo->regionCount);
    for (uint32_t i = 0u; i < pBlitImageInfo->regionCount; ++i) {
        const auto& r = pBlitImageInfo->pRegions[i];
        regs.push_back({
            pack_layers(r.srcSubresource),
            {pack_offset3d(r.srcOffsets[0]), pack_offset3d(r.srcOffsets[1])},
            pack_layers(r.dstSubresource),
            {pack_offset3d(r.dstOffsets[0]), pack_offset3d(r.dstOffsets[1])},
        });
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdBlitImage2) ||
        !stream_.write_pod<uint64_t>(to_wire_id(pBlitImageInfo->srcImage)) ||
        !stream_.write_pod<uint32_t>(static_cast<uint32_t>(pBlitImageInfo->srcImageLayout)) ||
        !stream_.write_pod<uint64_t>(to_wire_id(pBlitImageInfo->dstImage)) ||
        !stream_.write_pod<uint32_t>(static_cast<uint32_t>(pBlitImageInfo->dstImageLayout)) ||
        !stream_.write_array<qiv::gfx::vk_wire::WireImageBlit>(regs) ||
        !stream_.write_pod<uint32_t>(static_cast<uint32_t>(pBlitImageInfo->filter))) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_resolve_image2(const VkResolveImageInfo2* pResolveImageInfo) {
    if (!ensure_recording()) {
        return;
    }
    if (pResolveImageInfo == nullptr) {
        fail();
        return;
    }
    if (pResolveImageInfo->regionCount == 0u) {
        return;
    }
    if (pResolveImageInfo->pRegions == nullptr) {
        fail();
        return;
    }
    std::vector<qiv::gfx::vk_wire::WireImageResolve> regs;
    regs.reserve(pResolveImageInfo->regionCount);
    for (uint32_t i = 0u; i < pResolveImageInfo->regionCount; ++i) {
        const auto& r = pResolveImageInfo->pRegions[i];
        regs.push_back({
            pack_layers(r.srcSubresource),
            pack_offset3d(r.srcOffset),
            pack_layers(r.dstSubresource),
            pack_offset3d(r.dstOffset),
            pack_extent3d(r.extent),
        });
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdResolveImage2) ||
        !stream_.write_pod<uint64_t>(to_wire_id(pResolveImageInfo->srcImage)) ||
        !stream_.write_pod<uint32_t>(static_cast<uint32_t>(pResolveImageInfo->srcImageLayout)) ||
        !stream_.write_pod<uint64_t>(to_wire_id(pResolveImageInfo->dstImage)) ||
        !stream_.write_pod<uint32_t>(static_cast<uint32_t>(pResolveImageInfo->dstImageLayout)) ||
        !stream_.write_array<qiv::gfx::vk_wire::WireImageResolve>(regs)) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_begin_rendering(const VkRenderingInfo* pRenderingInfo) {
    if (!ensure_recording()) {
        return;
    }
    if (pRenderingInfo == nullptr ||
        (pRenderingInfo->colorAttachmentCount > 0u && pRenderingInfo->pColorAttachments == nullptr)) {
        fail();
        return;
    }
    std::vector<qiv::gfx::vk_wire::WireRenderingAttachment> colors;
    colors.reserve(pRenderingInfo->colorAttachmentCount);
    for (uint32_t i = 0u; i < pRenderingInfo->colorAttachmentCount; ++i) {
        colors.push_back(pack_rendering_att(pRenderingInfo->pColorAttachments[i]));
    }
    const uint8_t has_depth = (pRenderingInfo->pDepthAttachment != nullptr) ? 1u : 0u;
    const uint8_t has_stencil = (pRenderingInfo->pStencilAttachment != nullptr) ? 1u : 0u;

    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdBeginRendering) ||
        !stream_.write_pod<uint32_t>(static_cast<uint32_t>(pRenderingInfo->flags)) ||
        !stream_.write_pod(pack_rect2d(pRenderingInfo->renderArea)) ||
        !stream_.write_pod<uint32_t>(pRenderingInfo->layerCount) ||
        !stream_.write_pod<uint32_t>(pRenderingInfo->viewMask) ||
        !stream_.write_array<qiv::gfx::vk_wire::WireRenderingAttachment>(colors) ||
        !stream_.write_pod<uint8_t>(has_depth)) {
        fail();
        return;
    }
    if (has_depth != 0u &&
        !stream_.write_pod(pack_rendering_att(*pRenderingInfo->pDepthAttachment))) {
        fail();
        return;
    }
    if (!stream_.write_pod<uint8_t>(has_stencil)) {
        fail();
        return;
    }
    if (has_stencil != 0u &&
        !stream_.write_pod(pack_rendering_att(*pRenderingInfo->pStencilAttachment))) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_end_rendering() {
    if (!ensure_recording()) {
        return;
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdEndRendering)) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_set_cull_mode(VkCullModeFlags cullMode) {
    if (!ensure_recording()) {
        return;
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdSetCullMode) ||
        !stream_.write_pod(QivVkPodCmdSetCullMode{static_cast<uint32_t>(cullMode)})) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_set_front_face(VkFrontFace frontFace) {
    if (!ensure_recording()) {
        return;
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdSetFrontFace) ||
        !stream_.write_pod(QivVkPodCmdSetFrontFace{static_cast<uint32_t>(frontFace)})) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_set_primitive_topology(VkPrimitiveTopology primitiveTopology) {
    if (!ensure_recording()) {
        return;
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdSetPrimitiveTopology) ||
        !stream_.write_pod(QivVkPodCmdSetPrimitiveTopology{static_cast<uint32_t>(primitiveTopology)})) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_set_viewport_with_count(
    uint32_t viewportCount,
    const VkViewport* pViewports) {
    if (!ensure_recording() || viewportCount == 0u) {
        return;
    }
    if (pViewports == nullptr) {
        fail();
        return;
    }
    std::vector<qiv::gfx::vk_wire::WireViewport> w_vps;
    w_vps.reserve(viewportCount);
    for (uint32_t i = 0u; i < viewportCount; ++i) {
        w_vps.push_back(pack_viewport(pViewports[i]));
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdSetViewportWithCount) ||
        !stream_.write_array<qiv::gfx::vk_wire::WireViewport>(w_vps)) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_set_scissor_with_count(
    uint32_t scissorCount,
    const VkRect2D* pScissors) {
    if (!ensure_recording() || scissorCount == 0u) {
        return;
    }
    if (pScissors == nullptr) {
        fail();
        return;
    }
    std::vector<qiv::gfx::vk_wire::WireRect2D> w_scs;
    w_scs.reserve(scissorCount);
    for (uint32_t i = 0u; i < scissorCount; ++i) {
        w_scs.push_back(pack_rect2d(pScissors[i]));
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdSetScissorWithCount) ||
        !stream_.write_array<qiv::gfx::vk_wire::WireRect2D>(w_scs)) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_bind_vertex_buffers2(
    uint32_t firstBinding,
    uint32_t bindingCount,
    const VkBuffer* pBuffers,
    const VkDeviceSize* pOffsets,
    const VkDeviceSize* pSizes,
    const VkDeviceSize* pStrides) {
    if (!ensure_recording() || bindingCount == 0u) {
        return;
    }
    if (pBuffers == nullptr || pOffsets == nullptr) {
        fail();
        return;
    }
    std::vector<uint64_t> buf_ids;
    std::vector<uint64_t> offs;
    std::vector<uint64_t> sizes;
    std::vector<uint64_t> strides;
    buf_ids.reserve(bindingCount);
    offs.reserve(bindingCount);
    if (pSizes != nullptr) {
        sizes.reserve(bindingCount);
    }
    if (pStrides != nullptr) {
        strides.reserve(bindingCount);
    }
    for (uint32_t i = 0u; i < bindingCount; ++i) {
        buf_ids.push_back(to_wire_id(pBuffers[i]));
        offs.push_back(static_cast<uint64_t>(pOffsets[i]));
        if (pSizes != nullptr) {
            sizes.push_back(static_cast<uint64_t>(pSizes[i]));
        }
        if (pStrides != nullptr) {
            strides.push_back(static_cast<uint64_t>(pStrides[i]));
        }
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdBindVertexBuffers2) ||
        !stream_.write_pod<uint32_t>(firstBinding) ||
        !stream_.write_array<uint64_t>(buf_ids) ||
        !stream_.write_array<uint64_t>(offs) ||
        !stream_.write_array<uint64_t>(sizes) ||
        !stream_.write_array<uint64_t>(strides)) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_set_depth_test_enable(VkBool32 depthTestEnable) {
    if (!ensure_recording()) {
        return;
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdSetDepthTestEnable) ||
        !stream_.write_pod(QivVkPodCmdSetDepthTestEnable{depthTestEnable != VK_FALSE ? 1u : 0u})) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_set_depth_write_enable(VkBool32 depthWriteEnable) {
    if (!ensure_recording()) {
        return;
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdSetDepthWriteEnable) ||
        !stream_.write_pod(QivVkPodCmdSetDepthWriteEnable{depthWriteEnable != VK_FALSE ? 1u : 0u})) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_set_depth_compare_op(VkCompareOp depthCompareOp) {
    if (!ensure_recording()) {
        return;
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdSetDepthCompareOp) ||
        !stream_.write_pod(QivVkPodCmdSetDepthCompareOp{static_cast<uint32_t>(depthCompareOp)})) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_set_depth_bounds_test_enable(VkBool32 depthBoundsTestEnable) {
    if (!ensure_recording()) {
        return;
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdSetDepthBoundsTestEnable) ||
        !stream_.write_pod(QivVkPodCmdSetDepthBoundsTestEnable{
            depthBoundsTestEnable != VK_FALSE ? 1u : 0u})) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_set_stencil_test_enable(VkBool32 stencilTestEnable) {
    if (!ensure_recording()) {
        return;
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdSetStencilTestEnable) ||
        !stream_.write_pod(QivVkPodCmdSetStencilTestEnable{
            stencilTestEnable != VK_FALSE ? 1u : 0u})) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_set_stencil_op(
    VkStencilFaceFlags faceMask,
    VkStencilOp failOp,
    VkStencilOp passOp,
    VkStencilOp depthFailOp,
    VkCompareOp compareOp) {
    if (!ensure_recording()) {
        return;
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdSetStencilOp) ||
        !stream_.write_pod(QivVkPodCmdSetStencilOp{
            static_cast<uint32_t>(faceMask),
            static_cast<uint32_t>(failOp),
            static_cast<uint32_t>(passOp),
            static_cast<uint32_t>(depthFailOp),
            static_cast<uint32_t>(compareOp),
        })) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_set_rasterizer_discard_enable(VkBool32 rasterizerDiscardEnable) {
    if (!ensure_recording()) {
        return;
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdSetRasterizerDiscardEnable) ||
        !stream_.write_pod(QivVkPodCmdSetRasterizerDiscardEnable{
            rasterizerDiscardEnable != VK_FALSE ? 1u : 0u})) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_set_depth_bias_enable(VkBool32 depthBiasEnable) {
    if (!ensure_recording()) {
        return;
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdSetDepthBiasEnable) ||
        !stream_.write_pod(QivVkPodCmdSetDepthBiasEnable{
            depthBiasEnable != VK_FALSE ? 1u : 0u})) {
        fail();
        return;
    }
    ++cmd_count_;
}

void QivVkCmdRecorder::cmd_set_primitive_restart_enable(VkBool32 primitiveRestartEnable) {
    if (!ensure_recording()) {
        return;
    }
    if (!stream_.write_pod<uint32_t>(QIV_VK_OP_vkCmdSetPrimitiveRestartEnable) ||
        !stream_.write_pod(QivVkPodCmdSetPrimitiveRestartEnable{
            primitiveRestartEnable != VK_FALSE ? 1u : 0u})) {
        fail();
        return;
    }
    ++cmd_count_;
}

} // namespace qiv::vk

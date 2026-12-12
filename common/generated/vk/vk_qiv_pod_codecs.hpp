// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Auto-generated from Khronos vk.xml by tools/gen_vk_codecs.py — DO NOT HAND-EDIT.
#pragma once

#include <cstdint>
#include <type_traits>

struct QivVkPodCmdDraw {
    uint32_t vertexCount = 0u;
    uint32_t instanceCount = 0u;
    uint32_t firstVertex = 0u;
    uint32_t firstInstance = 0u;
};
static_assert(sizeof(QivVkPodCmdDraw) == 16u, "QivVkPodCmdDraw size mismatch");
static_assert(std::is_trivially_copyable_v<QivVkPodCmdDraw>, "QivVkPodCmdDraw must be trivially copyable");
static_assert(std::is_standard_layout_v<QivVkPodCmdDraw>, "QivVkPodCmdDraw must be standard layout");
static_assert(std::has_unique_object_representations_v<QivVkPodCmdDraw>, "QivVkPodCmdDraw must have zero padding");

struct QivVkPodCmdDrawIndexed {
    uint32_t indexCount = 0u;
    uint32_t instanceCount = 0u;
    uint32_t firstIndex = 0u;
    int32_t vertexOffset = 0;
    uint32_t firstInstance = 0u;
};
static_assert(sizeof(QivVkPodCmdDrawIndexed) == 20u, "QivVkPodCmdDrawIndexed size mismatch");
static_assert(std::is_trivially_copyable_v<QivVkPodCmdDrawIndexed>, "QivVkPodCmdDrawIndexed must be trivially copyable");
static_assert(std::is_standard_layout_v<QivVkPodCmdDrawIndexed>, "QivVkPodCmdDrawIndexed must be standard layout");
static_assert(std::has_unique_object_representations_v<QivVkPodCmdDrawIndexed>, "QivVkPodCmdDrawIndexed must have zero padding");

struct QivVkPodCmdDispatch {
    uint32_t groupCountX = 0u;
    uint32_t groupCountY = 0u;
    uint32_t groupCountZ = 0u;
};
static_assert(sizeof(QivVkPodCmdDispatch) == 12u, "QivVkPodCmdDispatch size mismatch");
static_assert(std::is_trivially_copyable_v<QivVkPodCmdDispatch>, "QivVkPodCmdDispatch must be trivially copyable");
static_assert(std::is_standard_layout_v<QivVkPodCmdDispatch>, "QivVkPodCmdDispatch must be standard layout");
static_assert(std::has_unique_object_representations_v<QivVkPodCmdDispatch>, "QivVkPodCmdDispatch must have zero padding");

struct QivVkPodCmdSetLineWidth {
    float lineWidth = 0.0f;
};
static_assert(sizeof(QivVkPodCmdSetLineWidth) == 4u, "QivVkPodCmdSetLineWidth size mismatch");
static_assert(std::is_trivially_copyable_v<QivVkPodCmdSetLineWidth>, "QivVkPodCmdSetLineWidth must be trivially copyable");
static_assert(std::is_standard_layout_v<QivVkPodCmdSetLineWidth>, "QivVkPodCmdSetLineWidth must be standard layout");

struct QivVkPodCmdSetDepthBias {
    float depthBiasConstantFactor = 0.0f;
    float depthBiasClamp = 0.0f;
    float depthBiasSlopeFactor = 0.0f;
};
static_assert(sizeof(QivVkPodCmdSetDepthBias) == 12u, "QivVkPodCmdSetDepthBias size mismatch");
static_assert(std::is_trivially_copyable_v<QivVkPodCmdSetDepthBias>, "QivVkPodCmdSetDepthBias must be trivially copyable");
static_assert(std::is_standard_layout_v<QivVkPodCmdSetDepthBias>, "QivVkPodCmdSetDepthBias must be standard layout");

struct QivVkPodCmdSetDepthBounds {
    float minDepthBounds = 0.0f;
    float maxDepthBounds = 0.0f;
};
static_assert(sizeof(QivVkPodCmdSetDepthBounds) == 8u, "QivVkPodCmdSetDepthBounds size mismatch");
static_assert(std::is_trivially_copyable_v<QivVkPodCmdSetDepthBounds>, "QivVkPodCmdSetDepthBounds must be trivially copyable");
static_assert(std::is_standard_layout_v<QivVkPodCmdSetDepthBounds>, "QivVkPodCmdSetDepthBounds must be standard layout");

struct QivVkPodCmdSetStencilCompareMask {
    uint32_t faceMask = 0u;
    uint32_t compareMask = 0u;
};
static_assert(sizeof(QivVkPodCmdSetStencilCompareMask) == 8u, "QivVkPodCmdSetStencilCompareMask size mismatch");
static_assert(std::is_trivially_copyable_v<QivVkPodCmdSetStencilCompareMask>, "QivVkPodCmdSetStencilCompareMask must be trivially copyable");
static_assert(std::is_standard_layout_v<QivVkPodCmdSetStencilCompareMask>, "QivVkPodCmdSetStencilCompareMask must be standard layout");
static_assert(std::has_unique_object_representations_v<QivVkPodCmdSetStencilCompareMask>, "QivVkPodCmdSetStencilCompareMask must have zero padding");

struct QivVkPodCmdSetStencilWriteMask {
    uint32_t faceMask = 0u;
    uint32_t writeMask = 0u;
};
static_assert(sizeof(QivVkPodCmdSetStencilWriteMask) == 8u, "QivVkPodCmdSetStencilWriteMask size mismatch");
static_assert(std::is_trivially_copyable_v<QivVkPodCmdSetStencilWriteMask>, "QivVkPodCmdSetStencilWriteMask must be trivially copyable");
static_assert(std::is_standard_layout_v<QivVkPodCmdSetStencilWriteMask>, "QivVkPodCmdSetStencilWriteMask must be standard layout");
static_assert(std::has_unique_object_representations_v<QivVkPodCmdSetStencilWriteMask>, "QivVkPodCmdSetStencilWriteMask must have zero padding");

struct QivVkPodCmdSetStencilReference {
    uint32_t faceMask = 0u;
    uint32_t reference = 0u;
};
static_assert(sizeof(QivVkPodCmdSetStencilReference) == 8u, "QivVkPodCmdSetStencilReference size mismatch");
static_assert(std::is_trivially_copyable_v<QivVkPodCmdSetStencilReference>, "QivVkPodCmdSetStencilReference must be trivially copyable");
static_assert(std::is_standard_layout_v<QivVkPodCmdSetStencilReference>, "QivVkPodCmdSetStencilReference must be standard layout");
static_assert(std::has_unique_object_representations_v<QivVkPodCmdSetStencilReference>, "QivVkPodCmdSetStencilReference must have zero padding");

struct QivVkPodCmdSetCullMode {
    uint32_t cullMode = 0u;
};
static_assert(sizeof(QivVkPodCmdSetCullMode) == 4u, "QivVkPodCmdSetCullMode size mismatch");
static_assert(std::is_trivially_copyable_v<QivVkPodCmdSetCullMode>, "QivVkPodCmdSetCullMode must be trivially copyable");
static_assert(std::is_standard_layout_v<QivVkPodCmdSetCullMode>, "QivVkPodCmdSetCullMode must be standard layout");
static_assert(std::has_unique_object_representations_v<QivVkPodCmdSetCullMode>, "QivVkPodCmdSetCullMode must have zero padding");

struct QivVkPodCmdSetFrontFace {
    uint32_t frontFace = 0u;
};
static_assert(sizeof(QivVkPodCmdSetFrontFace) == 4u, "QivVkPodCmdSetFrontFace size mismatch");
static_assert(std::is_trivially_copyable_v<QivVkPodCmdSetFrontFace>, "QivVkPodCmdSetFrontFace must be trivially copyable");
static_assert(std::is_standard_layout_v<QivVkPodCmdSetFrontFace>, "QivVkPodCmdSetFrontFace must be standard layout");
static_assert(std::has_unique_object_representations_v<QivVkPodCmdSetFrontFace>, "QivVkPodCmdSetFrontFace must have zero padding");

struct QivVkPodCmdSetPrimitiveTopology {
    uint32_t primitiveTopology = 0u;
};
static_assert(sizeof(QivVkPodCmdSetPrimitiveTopology) == 4u, "QivVkPodCmdSetPrimitiveTopology size mismatch");
static_assert(std::is_trivially_copyable_v<QivVkPodCmdSetPrimitiveTopology>, "QivVkPodCmdSetPrimitiveTopology must be trivially copyable");
static_assert(std::is_standard_layout_v<QivVkPodCmdSetPrimitiveTopology>, "QivVkPodCmdSetPrimitiveTopology must be standard layout");
static_assert(std::has_unique_object_representations_v<QivVkPodCmdSetPrimitiveTopology>, "QivVkPodCmdSetPrimitiveTopology must have zero padding");

struct QivVkPodCmdSetDepthTestEnable {
    uint32_t depthTestEnable = 0u;
};
static_assert(sizeof(QivVkPodCmdSetDepthTestEnable) == 4u, "QivVkPodCmdSetDepthTestEnable size mismatch");
static_assert(std::is_trivially_copyable_v<QivVkPodCmdSetDepthTestEnable>, "QivVkPodCmdSetDepthTestEnable must be trivially copyable");
static_assert(std::is_standard_layout_v<QivVkPodCmdSetDepthTestEnable>, "QivVkPodCmdSetDepthTestEnable must be standard layout");
static_assert(std::has_unique_object_representations_v<QivVkPodCmdSetDepthTestEnable>, "QivVkPodCmdSetDepthTestEnable must have zero padding");

struct QivVkPodCmdSetDepthWriteEnable {
    uint32_t depthWriteEnable = 0u;
};
static_assert(sizeof(QivVkPodCmdSetDepthWriteEnable) == 4u, "QivVkPodCmdSetDepthWriteEnable size mismatch");
static_assert(std::is_trivially_copyable_v<QivVkPodCmdSetDepthWriteEnable>, "QivVkPodCmdSetDepthWriteEnable must be trivially copyable");
static_assert(std::is_standard_layout_v<QivVkPodCmdSetDepthWriteEnable>, "QivVkPodCmdSetDepthWriteEnable must be standard layout");
static_assert(std::has_unique_object_representations_v<QivVkPodCmdSetDepthWriteEnable>, "QivVkPodCmdSetDepthWriteEnable must have zero padding");

struct QivVkPodCmdSetDepthCompareOp {
    uint32_t depthCompareOp = 0u;
};
static_assert(sizeof(QivVkPodCmdSetDepthCompareOp) == 4u, "QivVkPodCmdSetDepthCompareOp size mismatch");
static_assert(std::is_trivially_copyable_v<QivVkPodCmdSetDepthCompareOp>, "QivVkPodCmdSetDepthCompareOp must be trivially copyable");
static_assert(std::is_standard_layout_v<QivVkPodCmdSetDepthCompareOp>, "QivVkPodCmdSetDepthCompareOp must be standard layout");
static_assert(std::has_unique_object_representations_v<QivVkPodCmdSetDepthCompareOp>, "QivVkPodCmdSetDepthCompareOp must have zero padding");

struct QivVkPodCmdSetDepthBoundsTestEnable {
    uint32_t depthBoundsTestEnable = 0u;
};
static_assert(sizeof(QivVkPodCmdSetDepthBoundsTestEnable) == 4u, "QivVkPodCmdSetDepthBoundsTestEnable size mismatch");
static_assert(std::is_trivially_copyable_v<QivVkPodCmdSetDepthBoundsTestEnable>, "QivVkPodCmdSetDepthBoundsTestEnable must be trivially copyable");
static_assert(std::is_standard_layout_v<QivVkPodCmdSetDepthBoundsTestEnable>, "QivVkPodCmdSetDepthBoundsTestEnable must be standard layout");
static_assert(std::has_unique_object_representations_v<QivVkPodCmdSetDepthBoundsTestEnable>, "QivVkPodCmdSetDepthBoundsTestEnable must have zero padding");

struct QivVkPodCmdSetStencilTestEnable {
    uint32_t stencilTestEnable = 0u;
};
static_assert(sizeof(QivVkPodCmdSetStencilTestEnable) == 4u, "QivVkPodCmdSetStencilTestEnable size mismatch");
static_assert(std::is_trivially_copyable_v<QivVkPodCmdSetStencilTestEnable>, "QivVkPodCmdSetStencilTestEnable must be trivially copyable");
static_assert(std::is_standard_layout_v<QivVkPodCmdSetStencilTestEnable>, "QivVkPodCmdSetStencilTestEnable must be standard layout");
static_assert(std::has_unique_object_representations_v<QivVkPodCmdSetStencilTestEnable>, "QivVkPodCmdSetStencilTestEnable must have zero padding");

struct QivVkPodCmdSetStencilOp {
    uint32_t faceMask = 0u;
    uint32_t failOp = 0u;
    uint32_t passOp = 0u;
    uint32_t depthFailOp = 0u;
    uint32_t compareOp = 0u;
};
static_assert(sizeof(QivVkPodCmdSetStencilOp) == 20u, "QivVkPodCmdSetStencilOp size mismatch");
static_assert(std::is_trivially_copyable_v<QivVkPodCmdSetStencilOp>, "QivVkPodCmdSetStencilOp must be trivially copyable");
static_assert(std::is_standard_layout_v<QivVkPodCmdSetStencilOp>, "QivVkPodCmdSetStencilOp must be standard layout");
static_assert(std::has_unique_object_representations_v<QivVkPodCmdSetStencilOp>, "QivVkPodCmdSetStencilOp must have zero padding");

struct QivVkPodCmdSetRasterizerDiscardEnable {
    uint32_t rasterizerDiscardEnable = 0u;
};
static_assert(sizeof(QivVkPodCmdSetRasterizerDiscardEnable) == 4u, "QivVkPodCmdSetRasterizerDiscardEnable size mismatch");
static_assert(std::is_trivially_copyable_v<QivVkPodCmdSetRasterizerDiscardEnable>, "QivVkPodCmdSetRasterizerDiscardEnable must be trivially copyable");
static_assert(std::is_standard_layout_v<QivVkPodCmdSetRasterizerDiscardEnable>, "QivVkPodCmdSetRasterizerDiscardEnable must be standard layout");
static_assert(std::has_unique_object_representations_v<QivVkPodCmdSetRasterizerDiscardEnable>, "QivVkPodCmdSetRasterizerDiscardEnable must have zero padding");

struct QivVkPodCmdSetDepthBiasEnable {
    uint32_t depthBiasEnable = 0u;
};
static_assert(sizeof(QivVkPodCmdSetDepthBiasEnable) == 4u, "QivVkPodCmdSetDepthBiasEnable size mismatch");
static_assert(std::is_trivially_copyable_v<QivVkPodCmdSetDepthBiasEnable>, "QivVkPodCmdSetDepthBiasEnable must be trivially copyable");
static_assert(std::is_standard_layout_v<QivVkPodCmdSetDepthBiasEnable>, "QivVkPodCmdSetDepthBiasEnable must be standard layout");
static_assert(std::has_unique_object_representations_v<QivVkPodCmdSetDepthBiasEnable>, "QivVkPodCmdSetDepthBiasEnable must have zero padding");

struct QivVkPodCmdSetPrimitiveRestartEnable {
    uint32_t primitiveRestartEnable = 0u;
};
static_assert(sizeof(QivVkPodCmdSetPrimitiveRestartEnable) == 4u, "QivVkPodCmdSetPrimitiveRestartEnable size mismatch");
static_assert(std::is_trivially_copyable_v<QivVkPodCmdSetPrimitiveRestartEnable>, "QivVkPodCmdSetPrimitiveRestartEnable must be trivially copyable");
static_assert(std::is_standard_layout_v<QivVkPodCmdSetPrimitiveRestartEnable>, "QivVkPodCmdSetPrimitiveRestartEnable must be standard layout");
static_assert(std::has_unique_object_representations_v<QivVkPodCmdSetPrimitiveRestartEnable>, "QivVkPodCmdSetPrimitiveRestartEnable must have zero padding");

struct QivVkPodCmdBindIndexBuffer {
    uint64_t buffer = 0ULL;
    uint64_t offset = 0ULL;
    uint32_t indexType = 0u;
    uint32_t _pad0 = 0u;
};
static_assert(sizeof(QivVkPodCmdBindIndexBuffer) == 24u, "QivVkPodCmdBindIndexBuffer size mismatch");
static_assert(std::is_trivially_copyable_v<QivVkPodCmdBindIndexBuffer>, "QivVkPodCmdBindIndexBuffer must be trivially copyable");
static_assert(std::is_standard_layout_v<QivVkPodCmdBindIndexBuffer>, "QivVkPodCmdBindIndexBuffer must be standard layout");
static_assert(std::has_unique_object_representations_v<QivVkPodCmdBindIndexBuffer>, "QivVkPodCmdBindIndexBuffer must have zero padding");

struct QivVkPodCmdDrawIndirect {
    uint64_t buffer = 0ULL;
    uint64_t offset = 0ULL;
    uint32_t drawCount = 0u;
    uint32_t stride = 0u;
};
static_assert(sizeof(QivVkPodCmdDrawIndirect) == 24u, "QivVkPodCmdDrawIndirect size mismatch");
static_assert(std::is_trivially_copyable_v<QivVkPodCmdDrawIndirect>, "QivVkPodCmdDrawIndirect must be trivially copyable");
static_assert(std::is_standard_layout_v<QivVkPodCmdDrawIndirect>, "QivVkPodCmdDrawIndirect must be standard layout");
static_assert(std::has_unique_object_representations_v<QivVkPodCmdDrawIndirect>, "QivVkPodCmdDrawIndirect must have zero padding");

struct QivVkPodCmdDrawIndexedIndirect {
    uint64_t buffer = 0ULL;
    uint64_t offset = 0ULL;
    uint32_t drawCount = 0u;
    uint32_t stride = 0u;
};
static_assert(sizeof(QivVkPodCmdDrawIndexedIndirect) == 24u, "QivVkPodCmdDrawIndexedIndirect size mismatch");
static_assert(std::is_trivially_copyable_v<QivVkPodCmdDrawIndexedIndirect>, "QivVkPodCmdDrawIndexedIndirect must be trivially copyable");
static_assert(std::is_standard_layout_v<QivVkPodCmdDrawIndexedIndirect>, "QivVkPodCmdDrawIndexedIndirect must be standard layout");
static_assert(std::has_unique_object_representations_v<QivVkPodCmdDrawIndexedIndirect>, "QivVkPodCmdDrawIndexedIndirect must have zero padding");

struct QivVkPodCmdDrawIndirectCount {
    uint64_t buffer = 0ULL;
    uint64_t offset = 0ULL;
    uint64_t countBuffer = 0ULL;
    uint64_t countBufferOffset = 0ULL;
    uint32_t maxDrawCount = 0u;
    uint32_t stride = 0u;
};
static_assert(sizeof(QivVkPodCmdDrawIndirectCount) == 40u, "QivVkPodCmdDrawIndirectCount size mismatch");
static_assert(std::is_trivially_copyable_v<QivVkPodCmdDrawIndirectCount>, "QivVkPodCmdDrawIndirectCount must be trivially copyable");
static_assert(std::is_standard_layout_v<QivVkPodCmdDrawIndirectCount>, "QivVkPodCmdDrawIndirectCount must be standard layout");
static_assert(std::has_unique_object_representations_v<QivVkPodCmdDrawIndirectCount>, "QivVkPodCmdDrawIndirectCount must have zero padding");

struct QivVkPodCmdDrawIndexedIndirectCount {
    uint64_t buffer = 0ULL;
    uint64_t offset = 0ULL;
    uint64_t countBuffer = 0ULL;
    uint64_t countBufferOffset = 0ULL;
    uint32_t maxDrawCount = 0u;
    uint32_t stride = 0u;
};
static_assert(sizeof(QivVkPodCmdDrawIndexedIndirectCount) == 40u, "QivVkPodCmdDrawIndexedIndirectCount size mismatch");
static_assert(std::is_trivially_copyable_v<QivVkPodCmdDrawIndexedIndirectCount>, "QivVkPodCmdDrawIndexedIndirectCount must be trivially copyable");
static_assert(std::is_standard_layout_v<QivVkPodCmdDrawIndexedIndirectCount>, "QivVkPodCmdDrawIndexedIndirectCount must be standard layout");
static_assert(std::has_unique_object_representations_v<QivVkPodCmdDrawIndexedIndirectCount>, "QivVkPodCmdDrawIndexedIndirectCount must have zero padding");

struct QivVkPodCmdDispatchIndirect {
    uint64_t buffer = 0ULL;
    uint64_t offset = 0ULL;
};
static_assert(sizeof(QivVkPodCmdDispatchIndirect) == 16u, "QivVkPodCmdDispatchIndirect size mismatch");
static_assert(std::is_trivially_copyable_v<QivVkPodCmdDispatchIndirect>, "QivVkPodCmdDispatchIndirect must be trivially copyable");
static_assert(std::is_standard_layout_v<QivVkPodCmdDispatchIndirect>, "QivVkPodCmdDispatchIndirect must be standard layout");
static_assert(std::has_unique_object_representations_v<QivVkPodCmdDispatchIndirect>, "QivVkPodCmdDispatchIndirect must have zero padding");

struct QivVkPodCmdFillBuffer {
    uint64_t dstBuffer = 0ULL;
    uint64_t dstOffset = 0ULL;
    uint64_t size = 0ULL;
    uint32_t data = 0u;
    uint32_t _pad0 = 0u;
};
static_assert(sizeof(QivVkPodCmdFillBuffer) == 32u, "QivVkPodCmdFillBuffer size mismatch");
static_assert(std::is_trivially_copyable_v<QivVkPodCmdFillBuffer>, "QivVkPodCmdFillBuffer must be trivially copyable");
static_assert(std::is_standard_layout_v<QivVkPodCmdFillBuffer>, "QivVkPodCmdFillBuffer must be standard layout");
static_assert(std::has_unique_object_representations_v<QivVkPodCmdFillBuffer>, "QivVkPodCmdFillBuffer must have zero padding");

struct QivVkPodCmdBeginQuery {
    uint64_t queryPool = 0ULL;
    uint32_t query = 0u;
    uint32_t flags = 0u;
};
static_assert(sizeof(QivVkPodCmdBeginQuery) == 16u, "QivVkPodCmdBeginQuery size mismatch");
static_assert(std::is_trivially_copyable_v<QivVkPodCmdBeginQuery>, "QivVkPodCmdBeginQuery must be trivially copyable");
static_assert(std::is_standard_layout_v<QivVkPodCmdBeginQuery>, "QivVkPodCmdBeginQuery must be standard layout");
static_assert(std::has_unique_object_representations_v<QivVkPodCmdBeginQuery>, "QivVkPodCmdBeginQuery must have zero padding");

struct QivVkPodCmdEndQuery {
    uint64_t queryPool = 0ULL;
    uint32_t query = 0u;
    uint32_t _pad0 = 0u;
};
static_assert(sizeof(QivVkPodCmdEndQuery) == 16u, "QivVkPodCmdEndQuery size mismatch");
static_assert(std::is_trivially_copyable_v<QivVkPodCmdEndQuery>, "QivVkPodCmdEndQuery must be trivially copyable");
static_assert(std::is_standard_layout_v<QivVkPodCmdEndQuery>, "QivVkPodCmdEndQuery must be standard layout");
static_assert(std::has_unique_object_representations_v<QivVkPodCmdEndQuery>, "QivVkPodCmdEndQuery must have zero padding");

struct QivVkPodCmdResetQueryPool {
    uint64_t queryPool = 0ULL;
    uint32_t firstQuery = 0u;
    uint32_t queryCount = 0u;
};
static_assert(sizeof(QivVkPodCmdResetQueryPool) == 16u, "QivVkPodCmdResetQueryPool size mismatch");
static_assert(std::is_trivially_copyable_v<QivVkPodCmdResetQueryPool>, "QivVkPodCmdResetQueryPool must be trivially copyable");
static_assert(std::is_standard_layout_v<QivVkPodCmdResetQueryPool>, "QivVkPodCmdResetQueryPool must be standard layout");
static_assert(std::has_unique_object_representations_v<QivVkPodCmdResetQueryPool>, "QivVkPodCmdResetQueryPool must have zero padding");

struct QivVkPodCmdWriteTimestamp {
    uint32_t pipelineStage = 0u;
    uint32_t _pad0 = 0u;
    uint64_t queryPool = 0ULL;
    uint32_t query = 0u;
    uint32_t _pad1 = 0u;
};
static_assert(sizeof(QivVkPodCmdWriteTimestamp) == 24u, "QivVkPodCmdWriteTimestamp size mismatch");
static_assert(std::is_trivially_copyable_v<QivVkPodCmdWriteTimestamp>, "QivVkPodCmdWriteTimestamp must be trivially copyable");
static_assert(std::is_standard_layout_v<QivVkPodCmdWriteTimestamp>, "QivVkPodCmdWriteTimestamp must be standard layout");
static_assert(std::has_unique_object_representations_v<QivVkPodCmdWriteTimestamp>, "QivVkPodCmdWriteTimestamp must have zero padding");

namespace qiv::gfx {
using QivVkPodCmdDraw = ::QivVkPodCmdDraw;
using QivVkPodCmdDrawIndexed = ::QivVkPodCmdDrawIndexed;
using QivVkPodCmdDispatch = ::QivVkPodCmdDispatch;
using QivVkPodCmdSetLineWidth = ::QivVkPodCmdSetLineWidth;
using QivVkPodCmdSetDepthBias = ::QivVkPodCmdSetDepthBias;
using QivVkPodCmdSetDepthBounds = ::QivVkPodCmdSetDepthBounds;
using QivVkPodCmdSetStencilCompareMask = ::QivVkPodCmdSetStencilCompareMask;
using QivVkPodCmdSetStencilWriteMask = ::QivVkPodCmdSetStencilWriteMask;
using QivVkPodCmdSetStencilReference = ::QivVkPodCmdSetStencilReference;
using QivVkPodCmdSetCullMode = ::QivVkPodCmdSetCullMode;
using QivVkPodCmdSetFrontFace = ::QivVkPodCmdSetFrontFace;
using QivVkPodCmdSetPrimitiveTopology = ::QivVkPodCmdSetPrimitiveTopology;
using QivVkPodCmdSetDepthTestEnable = ::QivVkPodCmdSetDepthTestEnable;
using QivVkPodCmdSetDepthWriteEnable = ::QivVkPodCmdSetDepthWriteEnable;
using QivVkPodCmdSetDepthCompareOp = ::QivVkPodCmdSetDepthCompareOp;
using QivVkPodCmdSetDepthBoundsTestEnable = ::QivVkPodCmdSetDepthBoundsTestEnable;
using QivVkPodCmdSetStencilTestEnable = ::QivVkPodCmdSetStencilTestEnable;
using QivVkPodCmdSetStencilOp = ::QivVkPodCmdSetStencilOp;
using QivVkPodCmdSetRasterizerDiscardEnable = ::QivVkPodCmdSetRasterizerDiscardEnable;
using QivVkPodCmdSetDepthBiasEnable = ::QivVkPodCmdSetDepthBiasEnable;
using QivVkPodCmdSetPrimitiveRestartEnable = ::QivVkPodCmdSetPrimitiveRestartEnable;
using QivVkPodCmdBindIndexBuffer = ::QivVkPodCmdBindIndexBuffer;
using QivVkPodCmdDrawIndirect = ::QivVkPodCmdDrawIndirect;
using QivVkPodCmdDrawIndexedIndirect = ::QivVkPodCmdDrawIndexedIndirect;
using QivVkPodCmdDrawIndirectCount = ::QivVkPodCmdDrawIndirectCount;
using QivVkPodCmdDrawIndexedIndirectCount = ::QivVkPodCmdDrawIndexedIndirectCount;
using QivVkPodCmdDispatchIndirect = ::QivVkPodCmdDispatchIndirect;
using QivVkPodCmdFillBuffer = ::QivVkPodCmdFillBuffer;
using QivVkPodCmdBeginQuery = ::QivVkPodCmdBeginQuery;
using QivVkPodCmdEndQuery = ::QivVkPodCmdEndQuery;
using QivVkPodCmdResetQueryPool = ::QivVkPodCmdResetQueryPool;
using QivVkPodCmdWriteTimestamp = ::QivVkPodCmdWriteTimestamp;
} // namespace qiv::gfx

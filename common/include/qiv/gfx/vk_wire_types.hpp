// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <cstdint>
#include <type_traits>

namespace qiv::gfx::vk_wire {

// Fixed-layout wire POD records shared between VulkanWireDecoder (host) and
// the guest Vulkan 1.3 ICD (guest/android/hardware/qiv/vulkan/). All counts
// encoded via VkWireWriter::write_array<T> use a uint64_t element count.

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

struct WireAttachmentDescription2 {
    uint32_t flags = 0u;
    uint32_t format = 0u;
    uint32_t samples = 1u;
    uint32_t load_op = 0u;
    uint32_t store_op = 0u;
    uint32_t stencil_load_op = 0u;
    uint32_t stencil_store_op = 0u;
    uint32_t initial_layout = 0u;
    uint32_t final_layout = 0u;
    uint32_t has_stencil_layout = 0u;
    uint32_t stencil_initial_layout = 0u;
    uint32_t stencil_final_layout = 0u;
};
static_assert(sizeof(WireAttachmentDescription2) == 48u);
static_assert(std::is_trivially_copyable_v<WireAttachmentDescription2>);
static_assert(std::has_unique_object_representations_v<WireAttachmentDescription2>);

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
    uint32_t has_stencil_layout = 0u;
    uint32_t stencil_layout = 0u;
};
static_assert(sizeof(WireAttachmentRef2) == 20u);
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

struct WireSemaphoreSubmitInfo {
    uint64_t semaphore_id = 0ULL;
    uint64_t value = 0ULL;
    uint64_t stage_mask = 0ULL;
    uint32_t device_index = 0u;
    uint32_t pad0 = 0u;
};
static_assert(sizeof(WireSemaphoreSubmitInfo) == 32u);
static_assert(std::is_trivially_copyable_v<WireSemaphoreSubmitInfo>);
static_assert(std::has_unique_object_representations_v<WireSemaphoreSubmitInfo>);

struct WireCommandBufferSubmitInfo {
    uint64_t cmd_buf_id = 0ULL;
    uint32_t device_mask = 0u;
    uint32_t pad0 = 0u;
};
static_assert(sizeof(WireCommandBufferSubmitInfo) == 16u);
static_assert(std::is_trivially_copyable_v<WireCommandBufferSubmitInfo>);
static_assert(std::has_unique_object_representations_v<WireCommandBufferSubmitInfo>);

struct WireBufferCopy {
    uint64_t src_offset = 0ULL;
    uint64_t dst_offset = 0ULL;
    uint64_t size = 0ULL;
};
static_assert(sizeof(WireBufferCopy) == 24u);
static_assert(std::is_trivially_copyable_v<WireBufferCopy>);
static_assert(std::has_unique_object_representations_v<WireBufferCopy>);

struct WireImageSubresourceLayers {
    uint32_t aspect_mask = 0u;
    uint32_t mip_level = 0u;
    uint32_t base_array_layer = 0u;
    uint32_t layer_count = 0u;
};
static_assert(sizeof(WireImageSubresourceLayers) == 16u);
static_assert(std::is_trivially_copyable_v<WireImageSubresourceLayers>);
static_assert(std::has_unique_object_representations_v<WireImageSubresourceLayers>);

struct WireImageSubresourceRange {
    uint32_t aspect_mask = 0u;
    uint32_t base_mip_level = 0u;
    uint32_t level_count = 0u;
    uint32_t base_array_layer = 0u;
    uint32_t layer_count = 0u;
};
static_assert(sizeof(WireImageSubresourceRange) == 20u);
static_assert(std::is_trivially_copyable_v<WireImageSubresourceRange>);
static_assert(std::has_unique_object_representations_v<WireImageSubresourceRange>);

struct WireOffset3D {
    int32_t x = 0;
    int32_t y = 0;
    int32_t z = 0;
};
static_assert(sizeof(WireOffset3D) == 12u);
static_assert(std::is_trivially_copyable_v<WireOffset3D>);
static_assert(std::has_unique_object_representations_v<WireOffset3D>);

struct WireExtent3D {
    uint32_t width = 0u;
    uint32_t height = 0u;
    uint32_t depth = 0u;
};
static_assert(sizeof(WireExtent3D) == 12u);
static_assert(std::is_trivially_copyable_v<WireExtent3D>);
static_assert(std::has_unique_object_representations_v<WireExtent3D>);

struct WireBufferImageCopy {
    uint64_t buffer_offset = 0ULL;
    uint32_t buffer_row_length = 0u;
    uint32_t buffer_image_height = 0u;
    WireImageSubresourceLayers image_subresource{};
    WireOffset3D image_offset{};
    WireExtent3D image_extent{};
};
static_assert(sizeof(WireBufferImageCopy) == 56u);
static_assert(std::is_trivially_copyable_v<WireBufferImageCopy>);
static_assert(std::has_unique_object_representations_v<WireBufferImageCopy>);

struct WireImageCopy {
    WireImageSubresourceLayers src_subresource{};
    WireOffset3D src_offset{};
    WireImageSubresourceLayers dst_subresource{};
    WireOffset3D dst_offset{};
    WireExtent3D extent{};
};
static_assert(sizeof(WireImageCopy) == 68u);
static_assert(std::is_trivially_copyable_v<WireImageCopy>);
static_assert(std::has_unique_object_representations_v<WireImageCopy>);

struct WireImageBlit {
    WireImageSubresourceLayers src_subresource{};
    WireOffset3D src_offsets[2]{};
    WireImageSubresourceLayers dst_subresource{};
    WireOffset3D dst_offsets[2]{};
};
static_assert(sizeof(WireImageBlit) == 80u);
static_assert(std::is_trivially_copyable_v<WireImageBlit>);
static_assert(std::has_unique_object_representations_v<WireImageBlit>);

struct WireImageResolve {
    WireImageSubresourceLayers src_subresource{};
    WireOffset3D src_offset{};
    WireImageSubresourceLayers dst_subresource{};
    WireOffset3D dst_offset{};
    WireExtent3D extent{};
};
static_assert(sizeof(WireImageResolve) == 68u);
static_assert(std::is_trivially_copyable_v<WireImageResolve>);
static_assert(std::has_unique_object_representations_v<WireImageResolve>);

struct WireClearValue {
    uint32_t words[4]{};
};
static_assert(sizeof(WireClearValue) == 16u);
static_assert(std::is_trivially_copyable_v<WireClearValue>);
static_assert(std::has_unique_object_representations_v<WireClearValue>);

struct WireClearAttachment {
    uint32_t aspect_mask = 0u;
    uint32_t color_attachment = 0u;
    WireClearValue clear_value{};
};
static_assert(sizeof(WireClearAttachment) == 24u);
static_assert(std::is_trivially_copyable_v<WireClearAttachment>);
static_assert(std::has_unique_object_representations_v<WireClearAttachment>);

struct WireClearRect {
    WireRect2D rect{};
    uint32_t base_array_layer = 0u;
    uint32_t layer_count = 0u;
};
static_assert(sizeof(WireClearRect) == 24u);
static_assert(std::is_trivially_copyable_v<WireClearRect>);
static_assert(std::has_unique_object_representations_v<WireClearRect>);

struct WireRenderingAttachment {
    uint64_t image_view_id = 0ULL;
    uint32_t image_layout = 0u;
    uint32_t resolve_mode = 0u;
    uint64_t resolve_image_view_id = 0ULL;
    uint32_t resolve_image_layout = 0u;
    uint32_t load_op = 0u;
    uint32_t store_op = 0u;
    WireClearValue clear_value{};
    uint32_t pad0 = 0u;
};
static_assert(sizeof(WireRenderingAttachment) == 56u);
static_assert(std::is_trivially_copyable_v<WireRenderingAttachment>);
static_assert(std::has_unique_object_representations_v<WireRenderingAttachment>);

struct WireMemoryBarrier {
    uint32_t src_access_mask = 0u;
    uint32_t dst_access_mask = 0u;
};
static_assert(sizeof(WireMemoryBarrier) == 8u);
static_assert(std::is_trivially_copyable_v<WireMemoryBarrier>);
static_assert(std::has_unique_object_representations_v<WireMemoryBarrier>);

struct WireBufferMemoryBarrier {
    uint32_t src_access_mask = 0u;
    uint32_t dst_access_mask = 0u;
    uint32_t src_queue_family = 0u;
    uint32_t dst_queue_family = 0u;
    uint64_t buffer_id = 0ULL;
    uint64_t offset = 0ULL;
    uint64_t size = 0ULL;
};
static_assert(sizeof(WireBufferMemoryBarrier) == 40u);
static_assert(std::is_trivially_copyable_v<WireBufferMemoryBarrier>);
static_assert(std::has_unique_object_representations_v<WireBufferMemoryBarrier>);

struct WireImageMemoryBarrier {
    uint32_t src_access_mask = 0u;
    uint32_t dst_access_mask = 0u;
    uint32_t old_layout = 0u;
    uint32_t new_layout = 0u;
    uint32_t src_queue_family = 0u;
    uint32_t dst_queue_family = 0u;
    uint64_t image_id = 0ULL;
    WireImageSubresourceRange subresource_range{};
    uint32_t pad0 = 0u;
};
static_assert(sizeof(WireImageMemoryBarrier) == 56u);
static_assert(std::is_trivially_copyable_v<WireImageMemoryBarrier>);
static_assert(std::has_unique_object_representations_v<WireImageMemoryBarrier>);

struct WireMemoryBarrier2 {
    uint64_t src_stage_mask = 0ULL;
    uint64_t src_access_mask = 0ULL;
    uint64_t dst_stage_mask = 0ULL;
    uint64_t dst_access_mask = 0ULL;
};
static_assert(sizeof(WireMemoryBarrier2) == 32u);
static_assert(std::is_trivially_copyable_v<WireMemoryBarrier2>);
static_assert(std::has_unique_object_representations_v<WireMemoryBarrier2>);

struct WireBufferMemoryBarrier2 {
    uint64_t src_stage_mask = 0ULL;
    uint64_t src_access_mask = 0ULL;
    uint64_t dst_stage_mask = 0ULL;
    uint64_t dst_access_mask = 0ULL;
    uint32_t src_queue_family = 0u;
    uint32_t dst_queue_family = 0u;
    uint64_t buffer_id = 0ULL;
    uint64_t offset = 0ULL;
    uint64_t size = 0ULL;
};
static_assert(sizeof(WireBufferMemoryBarrier2) == 64u);
static_assert(std::is_trivially_copyable_v<WireBufferMemoryBarrier2>);
static_assert(std::has_unique_object_representations_v<WireBufferMemoryBarrier2>);

struct WireImageMemoryBarrier2 {
    uint64_t src_stage_mask = 0ULL;
    uint64_t src_access_mask = 0ULL;
    uint64_t dst_stage_mask = 0ULL;
    uint64_t dst_access_mask = 0ULL;
    uint32_t old_layout = 0u;
    uint32_t new_layout = 0u;
    uint32_t src_queue_family = 0u;
    uint32_t dst_queue_family = 0u;
    uint64_t image_id = 0ULL;
    WireImageSubresourceRange subresource_range{};
    uint32_t pad0 = 0u;
};
static_assert(sizeof(WireImageMemoryBarrier2) == 80u);
static_assert(std::is_trivially_copyable_v<WireImageMemoryBarrier2>);
static_assert(std::has_unique_object_representations_v<WireImageMemoryBarrier2>);

} // namespace qiv::gfx::vk_wire

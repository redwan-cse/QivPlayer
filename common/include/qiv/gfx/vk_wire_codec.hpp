// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#if __has_include("vk_qiv_wire.hpp")
#include "vk_qiv_opcodes.h"
#include "vk_qiv_pod_codecs.hpp"
#include "vk_qiv_wire.hpp"
#else
#include "../../../generated/vk/vk_qiv_opcodes.h"
#include "../../../generated/vk/vk_qiv_pod_codecs.hpp"
#include "../../../generated/vk/vk_qiv_wire.hpp"
#endif

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <optional>
#include <span>
#include <string_view>
#include <type_traits>
#include <vector>

struct QivVkReplyHeader {
    int32_t vk_result = 0;
    uint32_t payload_bytes = 0u;
    uint64_t serial = 0ULL;
};

static_assert(sizeof(QivVkReplyHeader) == 16u, "QivVkReplyHeader must be 16 bytes");
static_assert(std::is_trivially_copyable_v<QivVkReplyHeader>, "QivVkReplyHeader must be trivially copyable");
static_assert(std::is_standard_layout_v<QivVkReplyHeader>, "QivVkReplyHeader must be standard layout");
static_assert(
    std::has_unique_object_representations_v<QivVkReplyHeader>,
    "QivVkReplyHeader must have zero padding");

struct QivVkHandshakeRequest {
    uint32_t wire_protocol_version = QIV_VK_WIRE_PROTOCOL_VERSION;
    uint32_t reserved = 0u;
    uint64_t opcode_table_hash = QIV_VK_OPCODE_TABLE_HASH;
};

static_assert(sizeof(QivVkHandshakeRequest) == 16u, "QivVkHandshakeRequest must be 16 bytes");
static_assert(std::is_trivially_copyable_v<QivVkHandshakeRequest>, "QivVkHandshakeRequest must be trivially copyable");
static_assert(std::is_standard_layout_v<QivVkHandshakeRequest>, "QivVkHandshakeRequest must be standard layout");
static_assert(
    std::has_unique_object_representations_v<QivVkHandshakeRequest>,
    "QivVkHandshakeRequest must have zero padding");

namespace qiv::gfx {

inline constexpr uint32_t kQivVkHostCapsVersion = 2u;
inline constexpr uint32_t kMaxVkReplyPayloadBytes = kMaxVkPacketBytes - sizeof(QivVkReplyHeader);

// Core Vulkan 1.0 VkPhysicalDeviceFeatures bits in QivVkHostCapsPayload::feature_bits.
inline constexpr uint64_t kVkFeatRobustBufferAccess                      = 1ULL << 0;
inline constexpr uint64_t kVkFeatFullDrawIndexUint32                     = 1ULL << 1;
inline constexpr uint64_t kVkFeatImageCubeArray                          = 1ULL << 2;
inline constexpr uint64_t kVkFeatIndependentBlend                        = 1ULL << 3;
inline constexpr uint64_t kVkFeatGeometryShader                          = 1ULL << 4;
inline constexpr uint64_t kVkFeatTessellationShader                      = 1ULL << 5;
inline constexpr uint64_t kVkFeatSampleRateShading                       = 1ULL << 6;
inline constexpr uint64_t kVkFeatDualSrcBlend                            = 1ULL << 7;
inline constexpr uint64_t kVkFeatLogicOp                                 = 1ULL << 8;
inline constexpr uint64_t kVkFeatMultiDrawIndirect                       = 1ULL << 9;
inline constexpr uint64_t kVkFeatDrawIndirectFirstInstance               = 1ULL << 10;
inline constexpr uint64_t kVkFeatDepthClamp                              = 1ULL << 11;
inline constexpr uint64_t kVkFeatDepthBiasClamp                          = 1ULL << 12;
inline constexpr uint64_t kVkFeatFillModeNonSolid                        = 1ULL << 13;
inline constexpr uint64_t kVkFeatDepthBounds                             = 1ULL << 14;
inline constexpr uint64_t kVkFeatWideLines                               = 1ULL << 15;
inline constexpr uint64_t kVkFeatLargePoints                             = 1ULL << 16;
inline constexpr uint64_t kVkFeatAlphaToOne                              = 1ULL << 17;
inline constexpr uint64_t kVkFeatMultiViewport                           = 1ULL << 18;
inline constexpr uint64_t kVkFeatSamplerAnisotropy                       = 1ULL << 19;
inline constexpr uint64_t kVkFeatTextureCompressionETC2                  = 1ULL << 20;
inline constexpr uint64_t kVkFeatTextureCompressionASTC_LDR              = 1ULL << 21;
inline constexpr uint64_t kVkFeatTextureCompressionBC                    = 1ULL << 22;
inline constexpr uint64_t kVkFeatOcclusionQueryPrecise                   = 1ULL << 23;
inline constexpr uint64_t kVkFeatPipelineStatisticsQuery                 = 1ULL << 24;
inline constexpr uint64_t kVkFeatVertexPipelineStoresAndAtomics          = 1ULL << 25;
inline constexpr uint64_t kVkFeatFragmentStoresAndAtomics                = 1ULL << 26;
inline constexpr uint64_t kVkFeatShaderTessellationAndGeometryPointSize  = 1ULL << 27;
inline constexpr uint64_t kVkFeatShaderImageGatherExtended               = 1ULL << 28;
inline constexpr uint64_t kVkFeatShaderStorageImageExtendedFormats       = 1ULL << 29;
inline constexpr uint64_t kVkFeatShaderStorageImageMultisample           = 1ULL << 30;
inline constexpr uint64_t kVkFeatShaderStorageImageReadWithoutFormat     = 1ULL << 31;
inline constexpr uint64_t kVkFeatShaderStorageImageWriteWithoutFormat    = 1ULL << 32;
inline constexpr uint64_t kVkFeatShaderUniformBufferArrayDynamicIndexing = 1ULL << 33;
inline constexpr uint64_t kVkFeatShaderSampledImageArrayDynamicIndexing  = 1ULL << 34;
inline constexpr uint64_t kVkFeatShaderStorageBufferArrayDynamicIndexing = 1ULL << 35;
inline constexpr uint64_t kVkFeatShaderStorageImageArrayDynamicIndexing  = 1ULL << 36;
inline constexpr uint64_t kVkFeatShaderClipDistance                      = 1ULL << 37;
inline constexpr uint64_t kVkFeatShaderCullDistance                      = 1ULL << 38;
inline constexpr uint64_t kVkFeatShaderFloat64                           = 1ULL << 39;
inline constexpr uint64_t kVkFeatShaderInt64                             = 1ULL << 40;
inline constexpr uint64_t kVkFeatShaderInt16                             = 1ULL << 41;
inline constexpr uint64_t kVkFeatInheritedQueries                        = 1ULL << 42;

// Vulkan 1.1 features in QivVkHostCapsPayload::vk11_feature_bits.
inline constexpr uint64_t kVk11FeatStorageBuffer16BitAccess  = 1ULL << 0;
inline constexpr uint64_t kVk11FeatUniformAndStorageBuffer16 = 1ULL << 1;
inline constexpr uint64_t kVk11FeatStoragePushConstant16     = 1ULL << 2;
inline constexpr uint64_t kVk11FeatStorageInputOutput16      = 1ULL << 3;
inline constexpr uint64_t kVk11FeatMultiview                 = 1ULL << 4;
inline constexpr uint64_t kVk11FeatShaderDrawParameters      = 1ULL << 5;

// Vulkan 1.2 features in QivVkHostCapsPayload::vk12_feature_bits.
inline constexpr uint64_t kVk12FeatSamplerMirrorClampToEdge    = 1ULL << 0;
inline constexpr uint64_t kVk12FeatDrawIndirectCount           = 1ULL << 1;
inline constexpr uint64_t kVk12FeatStorageBuffer8BitAccess     = 1ULL << 2;
inline constexpr uint64_t kVk12FeatUniformAndStorageBuffer8Bit = 1ULL << 3;
inline constexpr uint64_t kVk12FeatStoragePushConstant8        = 1ULL << 4;
inline constexpr uint64_t kVk12FeatShaderFloat16               = 1ULL << 5;
inline constexpr uint64_t kVk12FeatShaderInt8                  = 1ULL << 6;
inline constexpr uint64_t kVk12FeatDescriptorIndexing          = 1ULL << 7;
inline constexpr uint64_t kVk12FeatRuntimeDescriptorArray      = 1ULL << 8;
inline constexpr uint64_t kVk12FeatSamplerFilterMinmax         = 1ULL << 9;
inline constexpr uint64_t kVk12FeatScalarBlockLayout           = 1ULL << 10;
inline constexpr uint64_t kVk12FeatImagelessFramebuffer        = 1ULL << 11;
inline constexpr uint64_t kVk12FeatUniformBufferStandardLayout = 1ULL << 12;
inline constexpr uint64_t kVk12FeatShaderSubgroupExtendedTypes = 1ULL << 13;
inline constexpr uint64_t kVk12FeatSeparateDepthStencilLayouts = 1ULL << 14;
inline constexpr uint64_t kVk12FeatHostQueryReset              = 1ULL << 15;
inline constexpr uint64_t kVk12FeatTimelineSemaphore           = 1ULL << 16;
inline constexpr uint64_t kVk12FeatVulkanMemoryModel           = 1ULL << 17;
inline constexpr uint64_t kVk12FeatVulkanMemoryModelDeviceScope = 1ULL << 18;
inline constexpr uint64_t kVk12FeatSubgroupBroadcastDynamicId  = 1ULL << 19;
inline constexpr uint64_t kVk12FeatBufferDeviceAddress         = 1ULL << 20;

// Core Vulkan API version constants (matching VK_MAKE_API_VERSION(0, major, minor, 0))
// without requiring <vulkan/vulkan.h> in lightweight common/host headers.
inline constexpr uint32_t kVkApiVersion1_0 = (1u << 22) | (0u << 12);
inline constexpr uint32_t kVkApiVersion1_1 = (1u << 22) | (1u << 12);
inline constexpr uint32_t kVkApiVersion1_2 = (1u << 22) | (2u << 12);
inline constexpr uint32_t kVkApiVersion1_3 = (1u << 22) | (3u << 12);

// Host-supported AND decoder-backed feature masks used to compute the honest
// guest-reported Vulkan API version and vendor SKU from a single source of truth.
struct GuestVkBacking {
    uint64_t v11 = 0ULL;
    uint64_t v12 = 0ULL;
    uint64_t v13 = 0ULL;
    bool buffer_device_address = false; // Enabled strictly with per-UID VkDevice isolation (D5/G7).
};

// Vulkan 1.3 features in QivVkHostCapsPayload::vk13_feature_bits.
inline constexpr uint64_t kVk13FeatRobustImageAccess                = 1ULL << 0;
inline constexpr uint64_t kVk13FeatInlineUniformBlock               = 1ULL << 1;
inline constexpr uint64_t kVk13FeatDescriptorBindingInlineUnifBlock = 1ULL << 2;
inline constexpr uint64_t kVk13FeatPipelineCreationCacheControl     = 1ULL << 3;
inline constexpr uint64_t kVk13FeatPrivateData                      = 1ULL << 4;
inline constexpr uint64_t kVk13FeatShaderDemoteToHelperInvocation   = 1ULL << 5;
inline constexpr uint64_t kVk13FeatShaderTerminateInvocation        = 1ULL << 6;
inline constexpr uint64_t kVk13FeatSubgroupSizeControl              = 1ULL << 7;
inline constexpr uint64_t kVk13FeatComputeFullSubgroups             = 1ULL << 8;
inline constexpr uint64_t kVk13FeatSynchronization2                 = 1ULL << 9;
inline constexpr uint64_t kVk13FeatTextureCompressionASTC_HDR       = 1ULL << 10;
inline constexpr uint64_t kVk13FeatShaderZeroInitializeWorkgroupMem = 1ULL << 11;
inline constexpr uint64_t kVk13FeatDynamicRendering                 = 1ULL << 12;
inline constexpr uint64_t kVk13FeatShaderIntegerDotProduct          = 1ULL << 13;
inline constexpr uint64_t kVk13FeatMaintenance4                     = 1ULL << 14;

// Mandatory core device features from the Vulkan 1.1, 1.2, and 1.3 "Feature Requirements"
// sections (matching dEQP-VK.info.device_mandatory_features).
inline constexpr uint64_t kMandatoryVk11 = kVk11FeatMultiview;
inline constexpr uint64_t kMandatoryVk12 =
    kVk12FeatSubgroupBroadcastDynamicId | kVk12FeatImagelessFramebuffer |
    kVk12FeatUniformBufferStandardLayout | kVk12FeatShaderSubgroupExtendedTypes |
    kVk12FeatSeparateDepthStencilLayouts | kVk12FeatHostQueryReset | kVk12FeatTimelineSemaphore;
inline constexpr uint64_t kMandatoryVk13 =
    kVk13FeatInlineUniformBlock | kVk13FeatPipelineCreationCacheControl |
    kVk13FeatPrivateData | kVk13FeatShaderDemoteToHelperInvocation |
    kVk13FeatShaderTerminateInvocation | kVk13FeatSubgroupSizeControl |
    kVk13FeatComputeFullSubgroups | kVk13FeatSynchronization2 |
    kVk13FeatShaderZeroInitializeWorkgroupMem | kVk13FeatDynamicRendering |
    kVk13FeatShaderIntegerDotProduct | kVk13FeatMaintenance4;

[[nodiscard]] constexpr uint32_t highest_fully_backed_api(
    uint32_t host_api,
    const GuestVkBacking& b) noexcept {
    if (host_api < kVkApiVersion1_1 || (b.v11 & kMandatoryVk11) != kMandatoryVk11) {
        return kVkApiVersion1_0;
    }
    if (host_api < kVkApiVersion1_2 || (b.v12 & kMandatoryVk12) != kMandatoryVk12) {
        return kVkApiVersion1_1;
    }
    if (host_api >= kVkApiVersion1_3 &&
        b.buffer_device_address &&
        (b.v12 & kVk12FeatBufferDeviceAddress) != 0ULL &&
        (b.v13 & kMandatoryVk13) == kMandatoryVk13) {
        return kVkApiVersion1_3;
    }
    return kVkApiVersion1_2;
}

[[nodiscard]] constexpr std::string_view gfx_sku_for(
    bool vulkan_enabled,
    uint32_t guest_api) noexcept {
    if (!vulkan_enabled || guest_api < kVkApiVersion1_1) {
        return "angle";
    }
    if (guest_api >= kVkApiVersion1_3) {
        return "vk13";
    }
    return (guest_api >= kVkApiVersion1_2) ? "vk12" : "vk11";
}

// Extension / transcode support bits in QivVkHostCapsPayload::ext_bits.
inline constexpr uint64_t kVkExtTimelineSemaphore        = 1ULL << 0;
inline constexpr uint64_t kVkExtSynchronization2         = 1ULL << 1;
inline constexpr uint64_t kVkExtDynamicRendering         = 1ULL << 2;
inline constexpr uint64_t kVkExtCreateRenderpass2        = 1ULL << 3;
inline constexpr uint64_t kVkExtCopyCommands2            = 1ULL << 4;
inline constexpr uint64_t kVkExtDescriptorUpdateTemplate = 1ULL << 5;
inline constexpr uint64_t kVkExtBindMemory2              = 1ULL << 6;
inline constexpr uint64_t kVkExtGetMemoryRequirements2   = 1ULL << 7;
inline constexpr uint64_t kVkExtDedicatedAllocation      = 1ULL << 8;
inline constexpr uint64_t kVkExtImagelessFramebuffer     = 1ULL << 9;
inline constexpr uint64_t kVkExtMaintenance1             = 1ULL << 10;
inline constexpr uint64_t kVkExtMaintenance2             = 1ULL << 11;
inline constexpr uint64_t kVkExtMaintenance3             = 1ULL << 12;
inline constexpr uint64_t kVkExtMaintenance4             = 1ULL << 13;
inline constexpr uint64_t kVkExtShaderFloat16Int8        = 1ULL << 14;
inline constexpr uint64_t kVkExtInlineUniformBlock       = 1ULL << 15;
inline constexpr uint64_t kVkExtExtendedDynamicState     = 1ULL << 16;
inline constexpr uint64_t kVkExtExtendedDynamicState2    = 1ULL << 17;
inline constexpr uint64_t kVkExtDrawIndirectCount        = 1ULL << 18;
inline constexpr uint64_t kVkExtNativeETC2                  = 1ULL << 19;
inline constexpr uint64_t kVkExtNativeASTC_LDR              = 1ULL << 20;
inline constexpr uint64_t kVkExtTranscodeETC2               = 1ULL << 21;
inline constexpr uint64_t kVkExtTranscodeASTC_LDR           = 1ULL << 22;
inline constexpr uint64_t kVkExtFmtD24UnormS8Uint           = 1ULL << 23;
inline constexpr uint64_t kVkExtFmtX8D24UnormPack32         = 1ULL << 24;
inline constexpr uint64_t kVkExtFmtD16UnormLinearFilter     = 1ULL << 25;
inline constexpr uint64_t kVkExtFmtD32SfloatLinearFilter    = 1ULL << 26;
inline constexpr uint64_t kVkExtFmtR32FloatLinearFilter     = 1ULL << 27;
inline constexpr uint64_t kVkExtFmtR32FloatBlend            = 1ULL << 28;
inline constexpr uint64_t kVkExtFmtR32FloatLinearTilingFilter = 1ULL << 29;

// Core Vulkan 1.2 depth/stencil resolve capabilities packed into QivVkHostCapsPayload::caps_reserved0
// (preserves sizeof(QivVkHostCapsPayload) == 592 and QIV_VK_WIRE_PROTOCOL_VERSION == 4).
inline constexpr uint32_t kVkResolveModeSampleZero = 0x1u;
inline constexpr uint32_t kVkResolveModeAverage    = 0x2u;
inline constexpr uint32_t kVkResolveModeMin        = 0x4u;
inline constexpr uint32_t kVkResolveModeMax        = 0x8u;
inline constexpr uint32_t kVkResolveDepthCoreMask  =
    kVkResolveModeSampleZero | kVkResolveModeAverage | kVkResolveModeMin | kVkResolveModeMax;
inline constexpr uint32_t kVkResolveStencilCoreMask =
    kVkResolveModeSampleZero | kVkResolveModeMin | kVkResolveModeMax;
inline constexpr uint32_t kVkCapsDsResolveStencilShift   = 4u;
inline constexpr uint32_t kVkCapsDsResolveIndependentNone = 1u << 8;
inline constexpr uint32_t kVkCapsDsResolveIndependent    = 1u << 9;
inline constexpr uint32_t kVkCapsDsResolvePopulated      = 1u << 10;

[[nodiscard]] constexpr uint32_t encode_ds_resolve_caps(
    uint32_t depth_modes,
    uint32_t stencil_modes,
    bool independent_resolve_none,
    bool independent_resolve) noexcept {
    const uint32_t d = (depth_modes & kVkResolveDepthCoreMask) | kVkResolveModeSampleZero;
    const uint32_t s = (stencil_modes & kVkResolveStencilCoreMask) | kVkResolveModeSampleZero;
    uint32_t word = kVkCapsDsResolvePopulated | d | (s << kVkCapsDsResolveStencilShift);
    if (independent_resolve_none) {
        word |= kVkCapsDsResolveIndependentNone;
    }
    if (independent_resolve) {
        word |= kVkCapsDsResolveIndependent;
    }
    return word;
}

constexpr void decode_ds_resolve_caps(
    uint32_t caps_word,
    uint32_t& out_depth_modes,
    uint32_t& out_stencil_modes,
    bool& out_independent_resolve_none,
    bool& out_independent_resolve) noexcept {
    if ((caps_word & kVkCapsDsResolvePopulated) == 0u) {
        out_depth_modes = kVkResolveModeSampleZero;
        out_stencil_modes = kVkResolveModeSampleZero;
        out_independent_resolve_none = false;
        out_independent_resolve = false;
        return;
    }
    out_depth_modes = (caps_word & kVkResolveDepthCoreMask) | kVkResolveModeSampleZero;
    out_stencil_modes =
        ((caps_word >> kVkCapsDsResolveStencilShift) & kVkResolveStencilCoreMask) | kVkResolveModeSampleZero;
    out_independent_resolve_none = (caps_word & kVkCapsDsResolveIndependentNone) != 0u;
    out_independent_resolve = (caps_word & kVkCapsDsResolveIndependent) != 0u;
}

} // namespace qiv::gfx

struct QivVkHostCapsPayload {
    uint64_t feature_bits = 0ULL;
    uint64_t vk11_feature_bits = 0ULL;
    uint64_t vk12_feature_bits = 0ULL;
    uint64_t vk13_feature_bits = 0ULL;
    uint64_t ext_bits = 0ULL;
    uint64_t device_local_heap_bytes = 0ULL;
    uint64_t host_visible_heap_bytes = 0ULL;
    uint64_t min_uniform_buffer_offset_alignment = 256ULL;
    uint64_t min_storage_buffer_offset_alignment = 256ULL;
    uint64_t min_texel_buffer_offset_alignment = 256ULL;
    uint64_t buffer_image_granularity = 1ULL;
    uint64_t non_coherent_atom_size = 64ULL;

    uint32_t struct_version = qiv::gfx::kQivVkHostCapsVersion;
    uint32_t api_version = 0u;
    uint32_t driver_version = 0u;
    uint32_t vendor_id = 0u;
    uint32_t device_id = 0u;
    uint32_t device_type = 0u;
    uint32_t max_image_dimension_2d = 0u;
    uint32_t max_image_dimension_3d = 0u;
    uint32_t max_image_dimension_cube = 0u;
    uint32_t max_image_array_layers = 0u;
    uint32_t max_uniform_buffer_range = 0u;
    uint32_t max_storage_buffer_range = 0u;
    uint32_t max_push_constants_size = 0u;
    uint32_t max_memory_allocation_count = 0u;
    uint32_t max_sampler_allocation_count = 0u;
    uint32_t max_bound_descriptor_sets = 0u;
    uint32_t max_per_stage_descriptor_samplers = 0u;
    uint32_t max_per_stage_descriptor_uniform_buffers = 0u;
    uint32_t max_per_stage_descriptor_storage_buffers = 0u;
    uint32_t max_per_stage_descriptor_sampled_images = 0u;
    uint32_t max_per_stage_descriptor_storage_images = 0u;
    uint32_t max_color_attachments = 0u;
    uint32_t max_compute_work_group_invocations = 0u;
    uint32_t max_compute_work_group_count[3]{};
    uint32_t max_compute_work_group_size[3]{};
    uint32_t max_compute_shared_memory_size = 0u;
    uint32_t max_framebuffer_width = 0u;
    uint32_t max_framebuffer_height = 0u;
    uint32_t max_viewports = 0u;
    uint32_t max_vertex_input_attributes = 0u;
    uint32_t max_vertex_input_bindings = 0u;
    uint32_t max_vertex_input_attribute_offset = 0u;
    uint32_t max_vertex_input_binding_stride = 0u;
    uint32_t max_vertex_output_components = 0u;
    uint32_t max_fragment_input_components = 0u;
    uint32_t max_fragment_output_attachments = 0u;
    uint32_t max_draw_indexed_index_value = 0u;
    uint32_t max_draw_indirect_count = 0u;
    uint32_t max_inline_uniform_block_size = 0u;
    uint32_t max_per_stage_descriptor_inline_uniform_blocks = 0u;
    uint32_t max_descriptor_set_inline_uniform_blocks = 0u;
    uint32_t subgroup_size = 0u;
    uint32_t supported_sample_counts_color = 0u;
    uint32_t supported_sample_counts_depth = 0u;
    float max_sampler_anisotropy = 1.0f;
    float max_sampler_lod_bias = 0.0f;
    float timestamp_period = 1.0f;
    uint32_t max_per_stage_resources = 0u;

    uint8_t pipeline_cache_uuid[16]{};
    char device_name[256]{};
    uint64_t opcode_table_hash = QIV_VK_OPCODE_TABLE_HASH;
    uint32_t wire_protocol_version = QIV_VK_WIRE_PROTOCOL_VERSION;
    uint32_t caps_reserved0 = 0u;
};

static_assert(sizeof(QivVkHostCapsPayload) == 592u, "QivVkHostCapsPayload must be 592 bytes");
static_assert(std::is_trivially_copyable_v<QivVkHostCapsPayload>, "QivVkHostCapsPayload must be trivially copyable");
static_assert(std::is_standard_layout_v<QivVkHostCapsPayload>, "QivVkHostCapsPayload must be standard layout");

namespace qiv::gfx {

using QivVkReplyHeader = ::QivVkReplyHeader;
using QivVkHandshakeRequest = ::QivVkHandshakeRequest;
using QivVkHostCapsPayload = ::QivVkHostCapsPayload;

[[nodiscard]] constexpr bool checked_mul_u64(uint64_t a, uint64_t b, uint64_t& out) noexcept {
    if (a != 0ULL && b > (std::numeric_limits<uint64_t>::max() / a)) {
        out = 0ULL;
        return false;
    }
    out = a * b;
    return true;
}

[[nodiscard]] constexpr bool checked_mul_size(size_t a, size_t b, size_t& out) noexcept {
    if (a != 0u && b > (std::numeric_limits<size_t>::max() / a)) {
        out = 0u;
        return false;
    }
    out = a * b;
    return true;
}

[[nodiscard]] inline bool validate_vk_reply_header(
    const uint8_t* buf,
    size_t len,
    QivVkReplyHeader& out) noexcept {
    if (buf == nullptr || len < sizeof(QivVkReplyHeader)) {
        return false;
    }
    std::memcpy(&out, buf, sizeof(out));
    if (out.payload_bytes > kMaxVkReplyPayloadBytes) {
        return false;
    }
    return true;
}

class VkWireWriter {
public:
    explicit VkWireWriter(bool reserve_packet_header = true) {
        reset(reserve_packet_header);
    }

    void reset(bool reserve_packet_header = true) {
        buf_.clear();
        has_header_ = reserve_packet_header;
        ok_ = true;
        if (has_header_) {
            buf_.resize(sizeof(QivVkPacketHeader), 0u);
        }
    }

    [[nodiscard]] bool ok() const noexcept { return ok_; }
    [[nodiscard]] size_t size() const noexcept { return buf_.size(); }
    [[nodiscard]] std::span<const uint8_t> bytes() const noexcept { return buf_; }

    [[nodiscard]] bool write_raw(const void* data, size_t len) {
        if (!ok_) {
            return false;
        }
        if (len == 0u) {
            return true;
        }
        if (data == nullptr) {
            ok_ = false;
            return false;
        }
        if (buf_.size() > static_cast<size_t>(kMaxVkPacketBytes) ||
            len > static_cast<size_t>(kMaxVkPacketBytes) - buf_.size()) {
            ok_ = false;
            return false;
        }
        const size_t old_sz = buf_.size();
        buf_.resize(old_sz + len);
        std::memcpy(buf_.data() + old_sz, data, len);
        return true;
    }

    template <typename T>
        requires(std::is_trivially_copyable_v<T>)
    [[nodiscard]] bool write_pod(const T& val) {
        return write_raw(&val, sizeof(T));
    }

    [[nodiscard]] bool write_bytes(const void* data, size_t len) {
        if (!ok_) {
            return false;
        }
        if (len > 0u && data == nullptr) {
            ok_ = false;
            return false;
        }
        if (len > static_cast<size_t>(std::numeric_limits<uint32_t>::max()) ||
            len > static_cast<size_t>(kMaxVkPacketBytes)) {
            ok_ = false;
            return false;
        }
        const auto len32 = static_cast<uint32_t>(len);
        if (!write_pod(len32)) {
            return false;
        }
        return write_raw(data, len);
    }

    [[nodiscard]] bool write_bytes(std::span<const uint8_t> data) {
        return write_bytes(data.data(), data.size());
    }

    [[nodiscard]] bool write_string(std::string_view sv) {
        return write_bytes(sv.data(), sv.size());
    }

    template <typename T>
        requires(std::is_trivially_copyable_v<T>)
    [[nodiscard]] bool write_array(const T* items, size_t count) {
        if (!ok_) {
            return false;
        }
        if (count > 0u && items == nullptr) {
            ok_ = false;
            return false;
        }
        size_t total_bytes = 0u;
        if (!checked_mul_size(count, sizeof(T), total_bytes) ||
            total_bytes > static_cast<size_t>(kMaxVkPacketBytes)) {
            ok_ = false;
            return false;
        }
        const auto count64 = static_cast<uint64_t>(count);
        if (!write_pod(count64)) {
            return false;
        }
        return write_raw(items, total_bytes);
    }

    template <typename T>
        requires(std::is_trivially_copyable_v<T>)
    [[nodiscard]] bool write_array(std::span<const T> items) {
        return write_array<T>(items.data(), items.size());
    }

    [[nodiscard]] std::vector<uint8_t> finish_packet(uint32_t opcode, uint64_t sync_id = 0ULL) {
        if (!ok_ || !has_header_ || !qiv_vk_opcode_is_valid(opcode) ||
            buf_.size() < sizeof(QivVkPacketHeader) ||
            buf_.size() > static_cast<size_t>(kMaxVkPacketBytes)) {
            return {};
        }
        QivVkPacketHeader hdr{};
        hdr.opcode = opcode;
        hdr.packet_len = static_cast<uint32_t>(buf_.size());
        hdr.sync_id = sync_id;
        std::memcpy(buf_.data(), &hdr, sizeof(hdr));
        std::vector<uint8_t> out = std::move(buf_);
        reset(has_header_);
        return out;
    }

    [[nodiscard]] std::vector<uint8_t> finish_reply(int32_t vk_result, uint64_t serial = 0ULL) {
        if (!ok_ || !has_header_ ||
            buf_.size() < sizeof(QivVkReplyHeader) ||
            buf_.size() > static_cast<size_t>(kMaxVkPacketBytes)) {
            return {};
        }
        QivVkReplyHeader hdr{};
        hdr.vk_result = vk_result;
        hdr.payload_bytes = static_cast<uint32_t>(buf_.size() - sizeof(QivVkReplyHeader));
        hdr.serial = serial;
        std::memcpy(buf_.data(), &hdr, sizeof(hdr));
        std::vector<uint8_t> out = std::move(buf_);
        reset(has_header_);
        return out;
    }

    [[nodiscard]] std::vector<uint8_t> take_raw() {
        if (!ok_) {
            return {};
        }
        std::vector<uint8_t> out = std::move(buf_);
        reset(has_header_);
        return out;
    }

private:
    std::vector<uint8_t> buf_;
    bool has_header_ = true;
    bool ok_ = true;
};

class VkWireReader {
public:
    explicit VkWireReader(std::span<const uint8_t> payload) noexcept
        : data_(payload.data()), size_(payload.size()) {}

    [[nodiscard]] static std::optional<VkWireReader> open_packet(
        std::span<const uint8_t> packet,
        QivVkPacketHeader& out_hdr) noexcept {
        if (!validate_vk_packet_header(packet.data(), packet.size(), out_hdr)) {
            return std::nullopt;
        }
        return VkWireReader(packet.subspan(
            sizeof(QivVkPacketHeader),
            static_cast<size_t>(out_hdr.packet_len) - sizeof(QivVkPacketHeader)));
    }

    [[nodiscard]] static std::optional<VkWireReader> open_reply(
        std::span<const uint8_t> reply,
        QivVkReplyHeader& out_hdr) noexcept {
        if (!validate_vk_reply_header(reply.data(), reply.size(), out_hdr)) {
            return std::nullopt;
        }
        if (static_cast<size_t>(out_hdr.payload_bytes) > reply.size() - sizeof(QivVkReplyHeader)) {
            return std::nullopt;
        }
        return VkWireReader(reply.subspan(
            sizeof(QivVkReplyHeader),
            static_cast<size_t>(out_hdr.payload_bytes)));
    }

    [[nodiscard]] bool ok() const noexcept { return ok_; }
    [[nodiscard]] size_t offset() const noexcept { return offset_; }
    [[nodiscard]] size_t size() const noexcept { return size_; }
    [[nodiscard]] size_t remaining() const noexcept {
        return (ok_ && offset_ <= size_) ? (size_ - offset_) : 0u;
    }
    [[nodiscard]] std::span<const uint8_t> remaining_span() const noexcept {
        return (ok_ && offset_ <= size_)
                   ? std::span<const uint8_t>(data_ + offset_, size_ - offset_)
                   : std::span<const uint8_t>{};
    }
    [[nodiscard]] bool at_end() const noexcept { return ok_ && offset_ == size_; }

    [[nodiscard]] bool skip(size_t n) noexcept {
        if (!ok_ || n > remaining()) {
            ok_ = false;
            return false;
        }
        offset_ += n;
        return true;
    }

    template <typename T>
        requires(std::is_trivially_copyable_v<T>)
    [[nodiscard]] bool read_pod(T& out) noexcept {
        if (!ok_ || sizeof(T) > remaining()) {
            ok_ = false;
            return false;
        }
        if constexpr (sizeof(T) > 0u) {
            std::memcpy(&out, data_ + offset_, sizeof(T));
            offset_ += sizeof(T);
        }
        return true;
    }

    template <typename T>
        requires(std::is_trivially_copyable_v<T>)
    [[nodiscard]] std::optional<T> read_pod() noexcept {
        T val{};
        if (!read_pod(val)) {
            return std::nullopt;
        }
        return val;
    }

    [[nodiscard]] bool read_bytes(
        std::span<const uint8_t>& out,
        size_t max_bytes = kMaxVkPacketBytes) noexcept {
        out = {};
        uint32_t len32 = 0u;
        if (!read_pod(len32)) {
            return false;
        }
        const auto len = static_cast<size_t>(len32);
        if (len > max_bytes || len > remaining()) {
            ok_ = false;
            return false;
        }
        if (len > 0u) {
            out = std::span<const uint8_t>(data_ + offset_, len);
            offset_ += len;
        }
        return true;
    }

    [[nodiscard]] std::optional<std::span<const uint8_t>> read_bytes(
        size_t max_bytes = kMaxVkPacketBytes) noexcept {
        std::span<const uint8_t> slice;
        if (!read_bytes(slice, max_bytes)) {
            return std::nullopt;
        }
        return slice;
    }

    [[nodiscard]] bool read_string(
        std::string_view& out,
        size_t max_bytes = 65536u) noexcept {
        out = {};
        std::span<const uint8_t> bytes;
        if (!read_bytes(bytes, max_bytes)) {
            return false;
        }
        if (!bytes.empty()) {
            out = std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        }
        return true;
    }

    template <typename T>
        requires(std::is_trivially_copyable_v<T>)
    [[nodiscard]] bool read_array(std::vector<T>& out, size_t max_count) {
        out.clear();
        uint64_t count64 = 0ULL;
        if (!read_pod(count64)) {
            return false;
        }
        if (count64 > static_cast<uint64_t>(max_count)) {
            ok_ = false;
            return false;
        }
        if constexpr (sizeof(T) > 0u) {
            uint64_t total_bytes64 = 0ULL;
            if (!checked_mul_u64(count64, static_cast<uint64_t>(sizeof(T)), total_bytes64)) {
                ok_ = false;
                return false;
            }
            if (total_bytes64 > static_cast<uint64_t>(remaining())) {
                ok_ = false;
                return false;
            }
            const auto count = static_cast<size_t>(count64);
            const auto total_bytes = static_cast<size_t>(total_bytes64);
            out.resize(count);
            if (total_bytes > 0u) {
                std::memcpy(out.data(), data_ + offset_, total_bytes);
                offset_ += total_bytes;
            }
        }
        return true;
    }

    template <typename T>
        requires(std::is_trivially_copyable_v<T>)
    [[nodiscard]] std::optional<std::vector<T>> read_array(size_t max_count) {
        std::vector<T> vec;
        if (!read_array(vec, max_count)) {
            return std::nullopt;
        }
        return vec;
    }

private:
    const uint8_t* data_ = nullptr;
    size_t size_ = 0u;
    size_t offset_ = 0u;
    bool ok_ = true;
};

} // namespace qiv::gfx

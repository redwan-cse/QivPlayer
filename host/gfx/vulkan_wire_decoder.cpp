// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "gfx/vulkan_resource_table.hpp"
#include "gfx/vulkan_cmd_replay.hpp"
#include "gfx/vulkan_spirv_validator.hpp"
#include "gfx/vulkan_wire_decoder.hpp"
#ifdef _WIN32
#include "gfx/angle_backend.hpp"
#include "gfx/texture_transcoder.hpp"
#endif
#include "gfx/vulkan_sync_thread.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstring>
#include <deque>
#include <limits>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace qiv::gfx {

namespace {

constexpr size_t kMaxWireArrayCount = 4096u;
constexpr size_t kMaxQueueFamilies = 16u;
constexpr size_t kMaxShaderCodeBytes = kMaxGuestSpirvBytes;
constexpr size_t kMaxPipelineBatch = 256u;
constexpr size_t kMaxShaderStages = 16u;
constexpr size_t kMaxRenderPassAttachments = 64u;
constexpr size_t kMaxRenderPassSubpasses = 64u;
constexpr size_t kMaxRenderPassDependencies = 256u;
constexpr uint32_t kMaxDescriptorBindingIndex = 4096u;
constexpr uint32_t kMaxDescriptorPoolSets = 65536u;
constexpr uint32_t kMaxDescriptorPoolCountPerType = 65536u;
constexpr size_t kMaxQueryPoolQueries = 65536u;
constexpr uint64_t kWaitSliceNs = 20ULL * 1000ULL * 1000ULL;

constexpr uint32_t kVkFormatEtc2First = 147u;
constexpr uint32_t kVkFormatEtc2EacLast = 156u;
constexpr uint32_t kVkFormatAstcFirst = 157u;
constexpr uint32_t kVkFormatAstcLast = 184u;

constexpr uint32_t kAllowedBufferUsageBits =
    VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
    VK_BUFFER_USAGE_TRANSFER_DST_BIT |
    VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT |
    VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT |
    VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
    VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
    VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
    VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
    VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT;

constexpr uint32_t kAllowedImageCreateFlags =
    VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT |
    VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT |
    VK_IMAGE_CREATE_ALIAS_BIT |
    VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT |
    VK_IMAGE_CREATE_BLOCK_TEXEL_VIEW_COMPATIBLE_BIT |
    VK_IMAGE_CREATE_EXTENDED_USAGE_BIT;

constexpr uint32_t kAllowedImageUsageBits =
    VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
    VK_IMAGE_USAGE_TRANSFER_DST_BIT |
    VK_IMAGE_USAGE_SAMPLED_BIT |
    VK_IMAGE_USAGE_STORAGE_BIT |
    VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
    VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT |
    VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT |
    VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT;

constexpr uint32_t kAllowedCoreShaderStageBits =
    VK_SHADER_STAGE_VERTEX_BIT |
    VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT |
    VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT |
    VK_SHADER_STAGE_GEOMETRY_BIT |
    VK_SHADER_STAGE_FRAGMENT_BIT |
    VK_SHADER_STAGE_COMPUTE_BIT;

constexpr uint32_t kAllowedPipelineCreateFlags =
    VK_PIPELINE_CREATE_DISABLE_OPTIMIZATION_BIT |
    VK_PIPELINE_CREATE_ALLOW_DERIVATIVES_BIT |
    VK_PIPELINE_CREATE_DERIVATIVE_BIT |
    VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT;

constexpr uint32_t kAllowedComputePipelineCreateFlags =
    kAllowedPipelineCreateFlags |
    VK_PIPELINE_CREATE_DISPATCH_BASE_BIT;

[[nodiscard]] bool validate_spirv_interface_limits(
    const SpirvStaticUse& su,
    const VulkanHostServices& svc) noexcept {
    if (su.has_invalid_interface_decor) {
        return false;
    }
    const auto& lim = svc.device_limits;
    for (const auto& ep : su.entry_points) {
        if (ep.has_invalid_interface_decor) {
            return false;
        }
        if (!svc.has_device_limits) {
            continue;
        }
        if (ep.clip_distance_count > lim.maxClipDistances ||
            ep.cull_distance_count > lim.maxCullDistances ||
            uint64_t{ep.clip_distance_count} + uint64_t{ep.cull_distance_count} >
                lim.maxCombinedClipAndCullDistances) {
            return false;
        }
        for (const auto& iv : ep.interface_vars) {
            if (iv.consumed_locations == 0u || iv.component >= 4u ||
                iv.last_loc_components == 0u ||
                iv.component + iv.last_loc_components > 4u) {
                return false;
            }
            const uint64_t end_loc = uint64_t{iv.location} + uint64_t{iv.consumed_locations};
            const uint64_t end_comp =
                (end_loc - 1ULL) * 4ULL + uint64_t{iv.component} + uint64_t{iv.last_loc_components};
            switch (ep.stage_bit) {
                case static_cast<uint32_t>(VK_SHADER_STAGE_VERTEX_BIT):
                    if (!iv.is_output) {
                        if (end_loc > lim.maxVertexInputAttributes) {
                            return false;
                        }
                    } else if (end_comp + ep.output_builtin_components > lim.maxVertexOutputComponents) {
                        return false;
                    }
                    break;
                case static_cast<uint32_t>(VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT):
                    if (!iv.is_output) {
                        if (end_comp + ep.input_builtin_components >
                            lim.maxTessellationControlPerVertexInputComponents) {
                            return false;
                        }
                    } else if (iv.is_patch) {
                        if (end_comp > lim.maxTessellationControlPerPatchOutputComponents) {
                            return false;
                        }
                    } else if (end_comp + ep.output_builtin_components >
                               lim.maxTessellationControlPerVertexOutputComponents) {
                        return false;
                    }
                    break;
                case static_cast<uint32_t>(VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT):
                    if (!iv.is_output) {
                        if (iv.is_patch) {
                            if (end_comp > lim.maxTessellationControlPerPatchOutputComponents) {
                                return false;
                            }
                        } else if (end_comp + ep.input_builtin_components >
                                   lim.maxTessellationEvaluationInputComponents) {
                            return false;
                        }
                    } else if (end_comp + ep.output_builtin_components >
                               lim.maxTessellationEvaluationOutputComponents) {
                        return false;
                    }
                    break;
                case static_cast<uint32_t>(VK_SHADER_STAGE_GEOMETRY_BIT):
                    if (!iv.is_output) {
                        if (end_comp + ep.input_builtin_components > lim.maxGeometryInputComponents) {
                            return false;
                        }
                    } else if (end_comp + ep.output_builtin_components > lim.maxGeometryOutputComponents) {
                        return false;
                    }
                    break;
                case static_cast<uint32_t>(VK_SHADER_STAGE_FRAGMENT_BIT):
                    if (!iv.is_output) {
                        if (end_comp + ep.input_builtin_components > lim.maxFragmentInputComponents) {
                            return false;
                        }
                    } else {
                        if (end_loc > lim.maxFragmentOutputAttachments ||
                            end_loc > lim.maxColorAttachments) {
                            return false;
                        }
                        if (iv.has_index && iv.blend_index > 0u) {
                            if ((svc.host_caps.feature_bits & kVkFeatDualSrcBlend) == 0ULL ||
                                iv.blend_index > 1u ||
                                end_loc > lim.maxFragmentDualSrcAttachments) {
                                return false;
                            }
                        }
                    }
                    break;
                default:
                    return false;
            }
        }
    }
    return true;
}

[[nodiscard]] uint32_t uncompressed_color_texel_bytes(uint32_t fmt) noexcept {
    if (fmt == 1u || (fmt >= 9u && fmt <= 15u)) {
        return 1u;
    }
    if ((fmt >= 2u && fmt <= 8u) || (fmt >= 16u && fmt <= 22u) || (fmt >= 70u && fmt <= 76u)) {
        return 2u;
    }
    if (fmt >= 23u && fmt <= 36u) {
        return 3u;
    }
    if ((fmt >= 37u && fmt <= 69u) || (fmt >= 77u && fmt <= 83u) ||
        (fmt >= 98u && fmt <= 100u) || fmt == 122u || fmt == 123u) {
        return 4u;
    }
    if (fmt >= 84u && fmt <= 90u) {
        return 6u;
    }
    if ((fmt >= 91u && fmt <= 97u) || (fmt >= 101u && fmt <= 103u) || (fmt >= 110u && fmt <= 112u)) {
        return 8u;
    }
    if (fmt >= 104u && fmt <= 106u) {
        return 12u;
    }
    if ((fmt >= 107u && fmt <= 109u) || (fmt >= 113u && fmt <= 115u)) {
        return 16u;
    }
    if (fmt >= 116u && fmt <= 118u) {
        return 24u;
    }
    if (fmt >= 119u && fmt <= 121u) {
        return 32u;
    }
    return 0u;
}

[[nodiscard]] bool is_valid_core_vk_format(uint32_t fmt) noexcept {
    return fmt > static_cast<uint32_t>(VK_FORMAT_UNDEFINED) &&
           fmt <= static_cast<uint32_t>(VK_FORMAT_ASTC_12x12_SRGB_BLOCK);
}

[[nodiscard]] bool is_compressed_core_vk_format(uint32_t fmt) noexcept {
    return fmt >= static_cast<uint32_t>(VK_FORMAT_BC1_RGB_UNORM_BLOCK) &&
           fmt <= static_cast<uint32_t>(VK_FORMAT_ASTC_12x12_SRGB_BLOCK);
}

[[nodiscard]] uint32_t core_vk_format_compat_class(uint32_t fmt) noexcept {
    if (const uint32_t bytes = uncompressed_color_texel_bytes(fmt); bytes != 0u) {
        return bytes * 8u;
    }
    if (fmt >= static_cast<uint32_t>(VK_FORMAT_D16_UNORM) &&
        fmt <= static_cast<uint32_t>(VK_FORMAT_D32_SFLOAT_S8_UINT)) {
        return 0x1000u + fmt;
    }
    if (is_compressed_core_vk_format(fmt)) {
        return 0x2000u + ((fmt - static_cast<uint32_t>(VK_FORMAT_BC1_RGB_UNORM_BLOCK)) / 2u);
    }
    return 0u;
}

[[nodiscard]] uint32_t compressed_vk_format_block_bits(uint32_t fmt) noexcept {
    if ((fmt >= static_cast<uint32_t>(VK_FORMAT_BC1_RGB_UNORM_BLOCK) &&
         fmt <= static_cast<uint32_t>(VK_FORMAT_BC1_RGBA_SRGB_BLOCK)) ||
        (fmt >= static_cast<uint32_t>(VK_FORMAT_BC4_UNORM_BLOCK) &&
         fmt <= static_cast<uint32_t>(VK_FORMAT_BC4_SNORM_BLOCK)) ||
        (fmt >= static_cast<uint32_t>(VK_FORMAT_ETC2_R8G8B8_UNORM_BLOCK) &&
         fmt <= static_cast<uint32_t>(VK_FORMAT_ETC2_R8G8B8A1_SRGB_BLOCK)) ||
        (fmt >= static_cast<uint32_t>(VK_FORMAT_EAC_R11_UNORM_BLOCK) &&
         fmt <= static_cast<uint32_t>(VK_FORMAT_EAC_R11_SNORM_BLOCK))) {
        return 64u;
    }
    if (is_compressed_core_vk_format(fmt)) {
        return 128u;
    }
    return 0u;
}

enum class VkFmtNumKind : uint8_t {
    Unknown = 0u,
    Float32 = 1u,
    Float64 = 2u,
    SInt32 = 3u,
    SInt64 = 4u,
    UInt32 = 5u,
    UInt64 = 6u,
};

[[nodiscard]] VkFmtNumKind vk_color_or_vertex_format_num_kind(uint32_t fmt) noexcept {
    if (fmt < static_cast<uint32_t>(VK_FORMAT_R4G4_UNORM_PACK8) ||
        fmt > static_cast<uint32_t>(VK_FORMAT_E5B9G9R9_UFLOAT_PACK32)) {
        return VkFmtNumKind::Unknown;
    }
    switch (static_cast<VkFormat>(fmt)) {
        case VK_FORMAT_R8_UINT:
        case VK_FORMAT_R8G8_UINT:
        case VK_FORMAT_R8G8B8_UINT:
        case VK_FORMAT_B8G8R8_UINT:
        case VK_FORMAT_R8G8B8A8_UINT:
        case VK_FORMAT_B8G8R8A8_UINT:
        case VK_FORMAT_A8B8G8R8_UINT_PACK32:
        case VK_FORMAT_A2R10G10B10_UINT_PACK32:
        case VK_FORMAT_A2B10G10R10_UINT_PACK32:
        case VK_FORMAT_R16_UINT:
        case VK_FORMAT_R16G16_UINT:
        case VK_FORMAT_R16G16B16_UINT:
        case VK_FORMAT_R16G16B16A16_UINT:
        case VK_FORMAT_R32_UINT:
        case VK_FORMAT_R32G32_UINT:
        case VK_FORMAT_R32G32B32_UINT:
        case VK_FORMAT_R32G32B32A32_UINT:
            return VkFmtNumKind::UInt32;
        case VK_FORMAT_R8_SINT:
        case VK_FORMAT_R8G8_SINT:
        case VK_FORMAT_R8G8B8_SINT:
        case VK_FORMAT_B8G8R8_SINT:
        case VK_FORMAT_R8G8B8A8_SINT:
        case VK_FORMAT_B8G8R8A8_SINT:
        case VK_FORMAT_A8B8G8R8_SINT_PACK32:
        case VK_FORMAT_A2R10G10B10_SINT_PACK32:
        case VK_FORMAT_A2B10G10R10_SINT_PACK32:
        case VK_FORMAT_R16_SINT:
        case VK_FORMAT_R16G16_SINT:
        case VK_FORMAT_R16G16B16_SINT:
        case VK_FORMAT_R16G16B16A16_SINT:
        case VK_FORMAT_R32_SINT:
        case VK_FORMAT_R32G32_SINT:
        case VK_FORMAT_R32G32B32_SINT:
        case VK_FORMAT_R32G32B32A32_SINT:
            return VkFmtNumKind::SInt32;
        case VK_FORMAT_R64_UINT:
        case VK_FORMAT_R64G64_UINT:
        case VK_FORMAT_R64G64B64_UINT:
        case VK_FORMAT_R64G64B64A64_UINT:
            return VkFmtNumKind::UInt64;
        case VK_FORMAT_R64_SINT:
        case VK_FORMAT_R64G64_SINT:
        case VK_FORMAT_R64G64B64_SINT:
        case VK_FORMAT_R64G64B64A64_SINT:
            return VkFmtNumKind::SInt64;
        case VK_FORMAT_R64_SFLOAT:
        case VK_FORMAT_R64G64_SFLOAT:
        case VK_FORMAT_R64G64B64_SFLOAT:
        case VK_FORMAT_R64G64B64A64_SFLOAT:
            return VkFmtNumKind::Float64;
        default:
            return VkFmtNumKind::Float32;
    }
}

[[nodiscard]] bool is_64bit_two_loc_vk_format(uint32_t fmt) noexcept {
    switch (static_cast<VkFormat>(fmt)) {
        case VK_FORMAT_R64G64B64_UINT:
        case VK_FORMAT_R64G64B64_SINT:
        case VK_FORMAT_R64G64B64_SFLOAT:
        case VK_FORMAT_R64G64B64A64_UINT:
        case VK_FORMAT_R64G64B64A64_SINT:
        case VK_FORMAT_R64G64B64A64_SFLOAT:
            return true;
        default:
            return false;
    }
}

[[nodiscard]] bool spirv_var_matches_vk_format(const SpirvInterfaceVar& iv, uint32_t fmt) noexcept {
    if (iv.numeric_class == 0u) {
        return true;
    }
    const VkFmtNumKind fk = vk_color_or_vertex_format_num_kind(fmt);
    if (fk == VkFmtNumKind::Unknown) {
        return true;
    }
    switch (iv.numeric_class) {
        case 1u:
        case 2u:
            return fk == VkFmtNumKind::Float32;
        case 3u:
            return fk == VkFmtNumKind::Float64;
        case 4u:
        case 5u:
        case 6u:
            return fk == (iv.is_signed ? VkFmtNumKind::SInt32 : VkFmtNumKind::UInt32);
        case 7u:
            return fk == (iv.is_signed ? VkFmtNumKind::SInt64 : VkFmtNumKind::UInt64);
        default:
            return true;
    }
}

[[nodiscard]] bool is_valid_shader_stage_mask(uint32_t mask, bool allow_zero = false) noexcept {
    if (mask == 0u) {
        return allow_zero;
    }
    if (mask == static_cast<uint32_t>(VK_SHADER_STAGE_ALL) ||
        mask == static_cast<uint32_t>(VK_SHADER_STAGE_ALL_GRAPHICS)) {
        return true;
    }
    return (mask & ~kAllowedCoreShaderStageBits) == 0u;
}

[[nodiscard]] bool stage_mask_covers_bit(uint32_t mask, uint32_t stage_bit) noexcept {
    if (mask == static_cast<uint32_t>(VK_SHADER_STAGE_ALL)) {
        return true;
    }
    if (mask == static_cast<uint32_t>(VK_SHADER_STAGE_ALL_GRAPHICS) &&
        stage_bit != static_cast<uint32_t>(VK_SHADER_STAGE_COMPUTE_BIT)) {
        return true;
    }
    return (mask & stage_bit) != 0u;
}

[[nodiscard]] bool spirv_resource_kind_matches_vk_descriptor_type(
    SpirvResourceKind kind, uint32_t desc_type) noexcept {
    switch (kind) {
        case SpirvResourceKind::Unknown:
            return true;
        case SpirvResourceKind::Sampler:
            return desc_type == static_cast<uint32_t>(VK_DESCRIPTOR_TYPE_SAMPLER);
        case SpirvResourceKind::CombinedImageSampler:
            return desc_type == static_cast<uint32_t>(VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER);
        case SpirvResourceKind::SampledImage:
            return desc_type == static_cast<uint32_t>(VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE);
        case SpirvResourceKind::StorageImage:
            return desc_type == static_cast<uint32_t>(VK_DESCRIPTOR_TYPE_STORAGE_IMAGE);
        case SpirvResourceKind::InputAttachment:
            return desc_type == static_cast<uint32_t>(VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT);
        case SpirvResourceKind::UniformTexelBuffer:
            return desc_type == static_cast<uint32_t>(VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER);
        case SpirvResourceKind::StorageTexelBuffer:
            return desc_type == static_cast<uint32_t>(VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER);
        case SpirvResourceKind::UniformBuffer:
            return desc_type == static_cast<uint32_t>(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) ||
                   desc_type == static_cast<uint32_t>(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC) ||
                   desc_type == static_cast<uint32_t>(VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK);
        case SpirvResourceKind::StorageBuffer:
            return desc_type == static_cast<uint32_t>(VK_DESCRIPTOR_TYPE_STORAGE_BUFFER) ||
                   desc_type == static_cast<uint32_t>(VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC);
    }
    return true;
}

[[nodiscard]] bool validate_entry_point_against_layout(
    const SpirvEntryPointUse& ep,
    const VulkanResourceTable::PipelineLayoutDef& layout_def,
    uint32_t stage_bit,
    const VulkanHostServices& svc,
    const VkSpecializationInfo* spec = nullptr) noexcept {
    for (uint32_t used_set : ep.used_descriptor_sets) {
        if (used_set >= layout_def.set_layouts.size() || !layout_def.set_layouts[used_set]) {
            return false;
        }
    }
    for (const auto& ub : ep.used_bindings) {
        if (ub.set >= layout_def.set_layouts.size() || !layout_def.set_layouts[ub.set]) {
            return false;
        }
        const auto& bindings = layout_def.set_layouts[ub.set]->bindings;
        const auto bit = bindings.find(ub.binding);
        if (bit == bindings.end() ||
            bit->second.descriptor_count == 0u ||
            !stage_mask_covers_bit(bit->second.stage_flags, stage_bit) ||
            !spirv_resource_kind_matches_vk_descriptor_type(ub.resource_kind, bit->second.descriptor_type)) {
            return false;
        }
    }
    if (ep.uses_push_constants) {
        bool covered = false;
        for (const auto& pr : layout_def.push_ranges) {
            if (stage_mask_covers_bit(pr.stage_flags, stage_bit)) {
                covered = true;
                break;
            }
        }
        if (!covered) {
            return false;
        }
    }
    if (stage_bit == static_cast<uint32_t>(VK_SHADER_STAGE_COMPUTE_BIT) &&
        svc.has_device_limits &&
        ep.has_local_size) {
        std::array<uint32_t, 3> ls = ep.local_size;
        if (spec != nullptr && spec->pMapEntries != nullptr && spec->pData != nullptr) {
            const auto* raw = static_cast<const uint8_t*>(spec->pData);
            for (size_t k = 0u; k < 3u; ++k) {
                if (!ep.local_size_is_spec[k]) {
                    continue;
                }
                for (uint32_t e = 0u; e < spec->mapEntryCount; ++e) {
                    const auto& me = spec->pMapEntries[e];
                    if (me.constantID == ep.local_size_spec_id[k] &&
                        me.size == sizeof(uint32_t) &&
                        me.offset <= spec->dataSize &&
                        sizeof(uint32_t) <= spec->dataSize - me.offset) {
                        std::memcpy(&ls[k], raw + me.offset, sizeof(uint32_t));
                        break;
                    }
                }
            }
        }
        const auto& lim = svc.device_limits;
        if (ls[0] == 0u || ls[1] == 0u || ls[2] == 0u ||
            ls[0] > lim.maxComputeWorkGroupSize[0] ||
            ls[1] > lim.maxComputeWorkGroupSize[1] ||
            ls[2] > lim.maxComputeWorkGroupSize[2]) {
            return false;
        }
        const uint64_t xy = uint64_t{ls[0]} * uint64_t{ls[1]};
        if (xy > lim.maxComputeWorkGroupInvocations ||
            xy * uint64_t{ls[2]} > lim.maxComputeWorkGroupInvocations) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool is_valid_dynamic_state(uint32_t d, const VulkanHostServices& svc) noexcept {
    switch (d) {
        case VK_DYNAMIC_STATE_VIEWPORT:
        case VK_DYNAMIC_STATE_SCISSOR:
        case VK_DYNAMIC_STATE_LINE_WIDTH:
        case VK_DYNAMIC_STATE_DEPTH_BIAS:
        case VK_DYNAMIC_STATE_BLEND_CONSTANTS:
        case VK_DYNAMIC_STATE_DEPTH_BOUNDS:
        case VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK:
        case VK_DYNAMIC_STATE_STENCIL_WRITE_MASK:
        case VK_DYNAMIC_STATE_STENCIL_REFERENCE:
            return true;
        case VK_DYNAMIC_STATE_CULL_MODE:
        case VK_DYNAMIC_STATE_FRONT_FACE:
        case VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY:
        case VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT:
        case VK_DYNAMIC_STATE_SCISSOR_WITH_COUNT:
        case VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE:
        case VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE:
        case VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE:
        case VK_DYNAMIC_STATE_DEPTH_COMPARE_OP:
        case VK_DYNAMIC_STATE_DEPTH_BOUNDS_TEST_ENABLE:
        case VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE:
        case VK_DYNAMIC_STATE_STENCIL_OP:
            return svc.extended_dynamic_state_enabled;
        case VK_DYNAMIC_STATE_RASTERIZER_DISCARD_ENABLE:
        case VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE:
        case VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE:
            return svc.extended_dynamic_state2_enabled;
        default:
            return false;
    }
}

[[nodiscard]] bool is_etc2_or_eac_format(uint32_t vk_fmt) noexcept {
    return vk_fmt >= kVkFormatEtc2First && vk_fmt <= kVkFormatEtc2EacLast;
}

[[nodiscard]] bool is_astc_ldr_format(uint32_t vk_fmt) noexcept {
    return vk_fmt >= kVkFormatAstcFirst && vk_fmt <= kVkFormatAstcLast;
}

[[nodiscard]] bool map_transcoded_format(uint32_t guest_fmt, uint32_t& out_host_fmt) noexcept {
#ifdef _WIN32
    if (!is_transcodable_compressed_vk_format(guest_fmt)) {
        return false;
    }
    auto plan = validate_compressed_vk_upload(
        guest_fmt, 1u, 1u, TextureTranscoder::kMaxCompressedPayloadBytes);
    if (!plan.has_value()) {
        return false;
    }
    out_host_fmt = plan->dst_vk_format;
    return true;
#else
    (void)guest_fmt;
    (void)out_host_fmt;
    return false;
#endif
}

[[nodiscard]] bool is_benign_vk_result(VkResult res) noexcept {
    switch (res) {
        case VK_SUCCESS:
        case VK_NOT_READY:
        case VK_TIMEOUT:
        case VK_EVENT_SET:
        case VK_EVENT_RESET:
        case VK_INCOMPLETE:
        case VK_SUBOPTIMAL_KHR:
        case VK_PIPELINE_COMPILE_REQUIRED:
        case VK_ERROR_OUT_OF_DATE_KHR:
        case VK_ERROR_OUT_OF_HOST_MEMORY:
        case VK_ERROR_OUT_OF_DEVICE_MEMORY:
        case VK_ERROR_OUT_OF_POOL_MEMORY:
        case VK_ERROR_FRAGMENTED_POOL:
        case VK_ERROR_FRAGMENTATION:
        case VK_ERROR_TOO_MANY_OBJECTS:
        case VK_ERROR_MEMORY_MAP_FAILED:
        case VK_ERROR_FORMAT_NOT_SUPPORTED:
            return true;
        default:
            return false;
    }
}

[[nodiscard]] std::vector<uint8_t> make_reply(VkResult res, uint64_t serial) {
    VkWireWriter w;
    return w.finish_reply(static_cast<int32_t>(res), serial);
}

[[nodiscard]] uint32_t map_host_mem_bits_to_guest(
    const VulkanHostServices& svc,
    uint32_t host_bits) noexcept {
    uint32_t guest_bits = 0u;
    if ((host_bits & svc.device_local_type_mask) != 0u) {
        guest_bits |= 0x1u;
    }
    if ((host_bits & svc.host_coherent_type_mask) != 0u) {
        guest_bits |= 0x2u;
    }
    return guest_bits;
}

[[nodiscard]] bool resolve_host_memory_type(
    const VulkanHostServices& svc,
    uint32_t guest_type,
    uint32_t allowed_host_bits,
    uint32_t& out_host_type) noexcept {
    if (guest_type > 1u) {
        return false;
    }
    const uint32_t mask =
        (guest_type == 0u) ? svc.device_local_type_mask : svc.host_coherent_type_mask;
    const uint32_t preferred =
        (guest_type == 0u) ? svc.device_local_type_index : svc.host_coherent_type_index;
    const uint32_t eligible = (allowed_host_bits == 0u) ? mask : (mask & allowed_host_bits);
    if (eligible == 0u) {
        return false;
    }
    if (preferred != UINT32_MAX && (eligible & (1u << preferred)) != 0u) {
        out_host_type = preferred;
        return true;
    }
    for (uint32_t i = 0u; i < svc.memory_properties.memoryTypeCount && i < 32u; ++i) {
        if ((eligible & (1u << i)) != 0u) {
            out_host_type = i;
            return true;
        }
    }
    return false;
}

[[nodiscard]] VkMappedMemoryRange make_aligned_memory_range(
    VkDeviceMemory mem,
    uint64_t offset,
    uint64_t size,
    uint64_t alloc_size,
    uint64_t atom_size) noexcept {
    const uint64_t atom = (atom_size > 0ULL) ? atom_size : 1ULL;
    const uint64_t aligned_off = (offset / atom) * atom;
    const uint64_t end = offset + size;
    const uint64_t rem = end % atom;
    const uint64_t aligned_end = (rem == 0ULL) ? end : std::min(alloc_size, end + (atom - rem));
    VkMappedMemoryRange range{};
    range.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
    range.memory = mem;
    range.offset = aligned_off;
    range.size = (aligned_end >= alloc_size) ? VK_WHOLE_SIZE : (aligned_end - aligned_off);
    return range;
}

template <typename EntryT, typename LookupFn, typename EraseFn, typename DestroyFn>
[[nodiscard]] VkResult handle_simple_destroy(
    VkWireReader& reader,
    const VulkanHostServices& svc,
    VulkanResourceTable& table,
    LookupFn&& lookup,
    EraseFn&& erase,
    DestroyFn&& destroy_fn) {
    uint64_t id = 0ULL;
    if (!reader.read_pod(id) || !reader.at_end()) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (id == 0ULL) {
        return VK_SUCCESS;
    }
    EntryT* entry = lookup(id);
    if (entry == nullptr) {
        return VK_ERROR_UNKNOWN;
    }
    const uint64_t last_use = entry->last_use_serial;
    const auto native = entry->handle;
    (void)erase(id);
    if (native != VK_NULL_HANDLE && destroy_fn != nullptr) {
        table.retire_or_destroy(
            last_use,
            [device = svc.device, native, destroy_fn, counters = table.live_counters()]() {
                destroy_fn(device, native, nullptr);
                counters->track(-1);
            });
    }
    return VK_SUCCESS;
}

struct DecodedSpecInfo {
    std::vector<VkSpecializationMapEntry> map_entries;
    std::vector<uint8_t> data;
    VkSpecializationInfo vk_spec{};
    bool active = false;
};

[[nodiscard]] bool read_specialization_info(
    VkWireReader& reader,
    uint32_t has_spec,
    DecodedSpecInfo& out) {
    out = {};
    if (has_spec == 0u) {
        return true;
    }
    std::vector<vk_wire::WireSpecMapEntry> wire_entries;
    if (!reader.read_array(wire_entries, 256u)) {
        return false;
    }
    std::span<const uint8_t> spec_bytes;
    if (!reader.read_bytes(spec_bytes, 65536u)) {
        return false;
    }
    out.map_entries.reserve(wire_entries.size());
    for (const auto& we : wire_entries) {
        if (we.offset > spec_bytes.size() || we.size > spec_bytes.size() - we.offset) {
            return false;
        }
        VkSpecializationMapEntry e{};
        e.constantID = we.constant_id;
        e.offset = we.offset;
        e.size = we.size;
        out.map_entries.push_back(e);
    }
    out.data.assign(spec_bytes.begin(), spec_bytes.end());
    out.vk_spec.mapEntryCount = static_cast<uint32_t>(out.map_entries.size());
    out.vk_spec.pMapEntries = out.map_entries.empty() ? nullptr : out.map_entries.data();
    out.vk_spec.dataSize = out.data.size();
    out.vk_spec.pData = out.data.empty() ? nullptr : out.data.data();
    out.active = true;
    return true;
}

template <typename WaitFn>
[[nodiscard]] VkResult wait_with_abort_slices(
    uint64_t timeout_ns,
    const VulkanResourceTable& table,
    WaitFn&& wait_slice_fn) {
    const uint64_t max_wait_ns = table.services().max_wait_ns;
    if (max_wait_ns != 0ULL && timeout_ns > max_wait_ns) {
        timeout_ns = max_wait_ns;
    }
    if (timeout_ns == 0ULL) {
        return wait_slice_fn(0ULL);
    }
    const bool infinite =
        (max_wait_ns == 0ULL) && (timeout_ns == std::numeric_limits<uint64_t>::max());
    const auto start = std::chrono::steady_clock::now();
    auto elapsed_ns = [&start]() noexcept -> uint64_t {
        const auto now = std::chrono::steady_clock::now();
        if (now <= start) {
            return 0ULL;
        }
        const auto delta = std::chrono::duration_cast<std::chrono::nanoseconds>(now - start).count();
        return (delta > 0) ? static_cast<uint64_t>(delta) : 0ULL;
    };

    while (!table.abort_requested()) {
        uint64_t slice = kWaitSliceNs;
        if (!infinite) {
            const uint64_t elapsed = elapsed_ns();
            if (elapsed >= timeout_ns) {
                return VK_TIMEOUT;
            }
            slice = std::min(slice, timeout_ns - elapsed);
        }
        const VkResult res = wait_slice_fn(slice);
        if (res != VK_TIMEOUT) {
            return res;
        }
        if (!infinite && elapsed_ns() >= timeout_ns) {
            return VK_TIMEOUT;
        }
    }
    return VK_TIMEOUT;
}

[[nodiscard]] size_t descriptor_slot_element_size(uint32_t descriptor_type) noexcept {
    switch (descriptor_type) {
        case VK_DESCRIPTOR_TYPE_SAMPLER:
        case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER:
        case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
        case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
        case VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT:
            return sizeof(VkDescriptorImageInfo);
        case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
        case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
        case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC:
        case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC:
            return sizeof(VkDescriptorBufferInfo);
        case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
        case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER:
            return sizeof(VkBufferView);
        case VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK:
            return 1u;
        default:
            return 0u;
    }
}

[[nodiscard]] uint32_t descriptor_payload_kind_for_type(uint32_t descriptor_type) noexcept {
    switch (descriptor_type) {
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

[[nodiscard]] VkResult validate_and_resolve_pipeline_base(
    VulkanResourceTable& table,
    uint32_t expected_bind_point,
    uint32_t flags,
    std::span<const uint32_t> prev_flags,
    uint64_t base_pipe_id,
    int32_t base_idx,
    VkPipeline& out_base_pipe) noexcept {
    out_base_pipe = VK_NULL_HANDLE;
    if (base_idx < -1 ||
        (base_idx >= 0 && static_cast<size_t>(base_idx) >= prev_flags.size())) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    const bool is_derivative =
        (flags & static_cast<uint32_t>(VK_PIPELINE_CREATE_DERIVATIVE_BIT)) != 0u;
    if (!is_derivative) {
        if (base_pipe_id != 0ULL || base_idx != -1) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        return VK_SUCCESS;
    }
    const bool has_handle = (base_pipe_id != 0ULL);
    const bool has_index = (base_idx >= 0);
    if (has_handle == has_index) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (has_index) {
        if ((prev_flags[static_cast<size_t>(base_idx)] &
             static_cast<uint32_t>(VK_PIPELINE_CREATE_ALLOW_DERIVATIVES_BIT)) == 0u) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        return VK_SUCCESS;
    }
    const auto* bp = table.find_pipeline(base_pipe_id);
    if (bp == nullptr || bp->handle == VK_NULL_HANDLE) {
        return VK_ERROR_UNKNOWN;
    }
    if (!bp->allows_derivatives || bp->bind_point != expected_bind_point) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    out_base_pipe = bp->handle;
    return VK_SUCCESS;
}

} // namespace

struct VulkanWireDecoder::Impl {
    explicit Impl(VulkanHostServices svc)
        : table_owner(VulkanResourceTable::create(std::move(svc))), table(*table_owner) {}

    std::shared_ptr<VulkanResourceTable> table_owner;
    VulkanResourceTable& table;
    uint64_t next_serial = 1ULL;
    uint64_t last_serial = 0ULL;

    [[nodiscard]] VkResult ensure_memory_compatible_for_bind(
        VulkanResourceTable::MemoryEntry& mem,
        uint32_t allowed_host_bits) noexcept {
        if (allowed_host_bits == 0u ||
            (mem.host_memory_type_index < 32u &&
             (allowed_host_bits & (1u << mem.host_memory_type_index)) != 0u)) {
            return VK_SUCCESS;
        }
        if (mem.bind_count != 0u || mem.host_visible) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        const auto& svc = table.services();
        uint32_t new_type = UINT32_MAX;
        if (!resolve_host_memory_type(svc, mem.guest_memory_type_index, allowed_host_bits, new_type)) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        VulkanHandleReservation replacement(table.live_counters(), 1u);
        if (!replacement) {
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }
        VkMemoryAllocateInfo ai{};
        ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        ai.allocationSize = mem.allocation_size;
        ai.memoryTypeIndex = new_type;
        VkDeviceMemory new_mem = VK_NULL_HANDLE;
        const VkResult result = svc.vk->vkAllocateMemory(svc.device, &ai, nullptr, &new_mem);
        if (result != VK_SUCCESS) {
            return result;
        }
        if (new_mem == VK_NULL_HANDLE) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        if (mem.handle != VK_NULL_HANDLE) {
            svc.vk->vkFreeMemory(svc.device, mem.handle, nullptr);
        }
        mem.handle = new_mem;
        mem.host_memory_type_index = new_type;
        return VK_SUCCESS;
    }

    [[nodiscard]] std::vector<uint8_t> handle_packet(
        const QivVkPacketHeader& hdr,
        VkWireReader& reader,
        uint64_t serial,
        std::unique_lock<std::mutex>& table_lock,
        bool& out_supported) {
        out_supported = true;
        // Check abort/destroyed under table.mutex() before touching svc.vk or svc.device so a
        // stale VulkanWireDecoder never dispatches onto a destroyed VkDevice (or freed Impl).
        if (table.abort_requested() || table.is_destroyed() || table.protocol_violated()) {
            return make_reply(VK_ERROR_DEVICE_LOST, serial);
        }
        const auto& svc = table.services();
        const auto* vk = svc.vk;
        if (svc.device == VK_NULL_HANDLE || vk == nullptr) {
            return make_reply(VK_ERROR_DEVICE_LOST, serial);
        }

        switch (hdr.opcode) {
            case QIV_VK_OP_QIV_QUERY_HOST_CAPS: {
                QivVkHandshakeRequest hs{};
                if (!reader.read_pod(hs) || !reader.at_end() ||
                    hs.reserved != 0u ||
                    hs.wire_protocol_version != QIV_VK_WIRE_PROTOCOL_VERSION ||
                    hs.opcode_table_hash != QIV_VK_OPCODE_TABLE_HASH) {
                    return make_reply(VK_ERROR_INCOMPATIBLE_DRIVER, serial);
                }
                VkWireWriter rw;
                (void)rw.write_pod(svc.host_caps);
                return rw.finish_reply(VK_SUCCESS, serial);
            }
            case QIV_VK_OP_vkCreateBuffer:
                return handle_create_buffer(reader, serial);
            case QIV_VK_OP_vkDestroyBuffer:
                return make_reply(handle_destroy_buffer(reader), serial);
            case QIV_VK_OP_vkGetBufferMemoryRequirements:
            case QIV_VK_OP_vkGetBufferMemoryRequirements2:
            case QIV_VK_OP_vkGetBufferMemoryRequirements2KHR:
                return handle_get_buffer_memory_requirements(reader, serial);
            case QIV_VK_OP_vkGetBufferDeviceAddress:
                return handle_get_buffer_device_address(reader, serial);
            case QIV_VK_OP_vkCreateBufferView:
                return handle_create_buffer_view(reader, serial);
            case QIV_VK_OP_vkDestroyBufferView:
                return make_reply(handle_destroy_buffer_view(reader), serial);
            case QIV_VK_OP_vkCreateImage:
                return handle_create_image(reader, serial);
            case QIV_VK_OP_vkDestroyImage:
                return make_reply(handle_destroy_image(reader), serial);
            case QIV_VK_OP_vkGetImageMemoryRequirements:
            case QIV_VK_OP_vkGetImageMemoryRequirements2:
            case QIV_VK_OP_vkGetImageMemoryRequirements2KHR:
                return handle_get_image_memory_requirements(reader, serial);
            case QIV_VK_OP_QIV_BIND_ANDROID_COLOR_BUFFER:
                return handle_bind_android_color_buffer(reader, serial);
            case QIV_VK_OP_vkCreateImageView:
                return handle_create_image_view(reader, serial);
            case QIV_VK_OP_vkDestroyImageView:
                return make_reply(handle_destroy_image_view(reader), serial);
            case QIV_VK_OP_vkCreateSampler:
                return handle_create_sampler(reader, serial);
            case QIV_VK_OP_vkDestroySampler:
                return make_reply(
                    handle_simple_destroy<VulkanResourceTable::SamplerEntry>(
                        reader, svc, table,
                        [this](uint64_t id) { return table.find_sampler(id); },
                        [this](uint64_t id) { return table.erase_sampler(id); },
                        vk->vkDestroySampler),
                    serial);
            case QIV_VK_OP_vkAllocateMemory:
                return handle_allocate_memory(reader, serial);
            case QIV_VK_OP_vkFreeMemory:
                return make_reply(handle_free_memory(reader), serial);
            case QIV_VK_OP_vkBindBufferMemory:
                return make_reply(handle_bind_buffer_memory(reader, false), serial);
            case QIV_VK_OP_vkBindBufferMemory2:
            case QIV_VK_OP_vkBindBufferMemory2KHR:
                return make_reply(handle_bind_buffer_memory(reader, true), serial);
            case QIV_VK_OP_vkBindImageMemory:
                return make_reply(handle_bind_image_memory(reader, false), serial);
            case QIV_VK_OP_vkBindImageMemory2:
            case QIV_VK_OP_vkBindImageMemory2KHR:
                return make_reply(handle_bind_image_memory(reader, true), serial);
            case QIV_VK_OP_QIV_MEMORY_UPLOAD:
                return make_reply(handle_memory_upload(reader, table_lock), serial);
            case QIV_VK_OP_QIV_MEMORY_DOWNLOAD:
                return handle_memory_download(reader, serial);
            case QIV_VK_OP_vkCreateShaderModule:
                return handle_create_shader_module(reader, serial);
            case QIV_VK_OP_vkDestroyShaderModule:
                return make_reply(
                    handle_simple_destroy<VulkanResourceTable::ShaderModuleEntry>(
                        reader, svc, table,
                        [this](uint64_t id) { return table.find_shader_module(id); },
                        [this](uint64_t id) { return table.erase_shader_module(id); },
                        vk->vkDestroyShaderModule),
                    serial);
            case QIV_VK_OP_vkCreateDescriptorSetLayout:
                return handle_create_descriptor_set_layout(reader, serial);
            case QIV_VK_OP_vkDestroyDescriptorSetLayout:
                return make_reply(
                    handle_simple_destroy<VulkanResourceTable::DescriptorSetLayoutEntry>(
                        reader, svc, table,
                        [this](uint64_t id) { return table.find_descriptor_set_layout(id); },
                        [this](uint64_t id) { return table.erase_descriptor_set_layout(id); },
                        vk->vkDestroyDescriptorSetLayout),
                    serial);
            case QIV_VK_OP_vkCreatePipelineLayout:
                return handle_create_pipeline_layout(reader, serial);
            case QIV_VK_OP_vkDestroyPipelineLayout:
                return make_reply(
                    handle_simple_destroy<VulkanResourceTable::PipelineLayoutEntry>(
                        reader, svc, table,
                        [this](uint64_t id) { return table.find_pipeline_layout(id); },
                        [this](uint64_t id) { return table.erase_pipeline_layout(id); },
                        vk->vkDestroyPipelineLayout),
                    serial);
            case QIV_VK_OP_vkCreateDescriptorPool:
                return handle_create_descriptor_pool(reader, serial);
            case QIV_VK_OP_vkDestroyDescriptorPool:
                return make_reply(handle_destroy_descriptor_pool(reader, table_lock), serial);
            case QIV_VK_OP_vkResetDescriptorPool:
                return make_reply(handle_reset_descriptor_pool(reader, table_lock), serial);
            case QIV_VK_OP_vkAllocateDescriptorSets:
                return handle_allocate_descriptor_sets(reader, serial);
            case QIV_VK_OP_vkFreeDescriptorSets:
                return make_reply(handle_free_descriptor_sets(reader, table_lock), serial);
            case QIV_VK_OP_vkUpdateDescriptorSets:
                return make_reply(handle_update_descriptor_sets(reader, table_lock), serial);
            case QIV_VK_OP_vkCreateDescriptorUpdateTemplate:
            case QIV_VK_OP_vkCreateDescriptorUpdateTemplateKHR:
                return handle_create_descriptor_update_template(reader, serial);
            case QIV_VK_OP_vkDestroyDescriptorUpdateTemplate:
            case QIV_VK_OP_vkDestroyDescriptorUpdateTemplateKHR: {
                auto destroy_dut = (vk->vkDestroyDescriptorUpdateTemplate != nullptr)
                                       ? vk->vkDestroyDescriptorUpdateTemplate
                                       : vk->vkDestroyDescriptorUpdateTemplateKHR;
                return make_reply(
                    handle_simple_destroy<VulkanResourceTable::DescriptorUpdateTemplateEntry>(
                        reader, svc, table,
                        [this](uint64_t id) { return table.find_descriptor_update_template(id); },
                        [this](uint64_t id) { return table.erase_descriptor_update_template(id); },
                        destroy_dut),
                    serial);
            }
            case QIV_VK_OP_vkUpdateDescriptorSetWithTemplate:
            case QIV_VK_OP_vkUpdateDescriptorSetWithTemplateKHR:
                return make_reply(handle_update_descriptor_set_with_template(reader, table_lock), serial);
            case QIV_VK_OP_vkCreateRenderPass:
                return handle_create_render_pass(reader, serial);
            case QIV_VK_OP_vkCreateRenderPass2:
            case QIV_VK_OP_vkCreateRenderPass2KHR:
                return handle_create_render_pass2(reader, serial);
            case QIV_VK_OP_vkDestroyRenderPass:
                return make_reply(
                    handle_simple_destroy<VulkanResourceTable::RenderPassEntry>(
                        reader, svc, table,
                        [this](uint64_t id) { return table.find_render_pass(id); },
                        [this](uint64_t id) { return table.erase_render_pass(id); },
                        vk->vkDestroyRenderPass),
                    serial);
            case QIV_VK_OP_vkCreateFramebuffer:
                return handle_create_framebuffer(reader, serial);
            case QIV_VK_OP_vkDestroyFramebuffer:
                return make_reply(handle_destroy_framebuffer(reader), serial);
            case QIV_VK_OP_vkCreateComputePipelines:
                return handle_create_compute_pipelines(reader, serial);
            case QIV_VK_OP_vkCreateGraphicsPipelines:
                return handle_create_graphics_pipelines(reader, serial);
            case QIV_VK_OP_vkDestroyPipeline:
                return make_reply(
                    handle_simple_destroy<VulkanResourceTable::PipelineEntry>(
                        reader, svc, table,
                        [this](uint64_t id) { return table.find_pipeline(id); },
                        [this](uint64_t id) { return table.erase_pipeline(id); },
                        vk->vkDestroyPipeline),
                    serial);
            case QIV_VK_OP_vkCreateCommandPool:
                return handle_create_command_pool(reader, serial);
            case QIV_VK_OP_vkDestroyCommandPool:
                return make_reply(handle_destroy_command_pool(reader, table_lock), serial);
            case QIV_VK_OP_vkResetCommandPool:
                return make_reply(handle_reset_command_pool(reader, table_lock), serial);
            case QIV_VK_OP_vkAllocateCommandBuffers:
                return handle_allocate_command_buffers(reader, serial);
            case QIV_VK_OP_vkFreeCommandBuffers:
                return make_reply(handle_free_command_buffers(reader, table_lock), serial);
            case QIV_VK_OP_vkResetCommandBuffer:
                return make_reply(handle_reset_command_buffer(reader, table_lock), serial);
            case QIV_VK_OP_vkCreateFence:
                return handle_create_fence(reader, serial);
            case QIV_VK_OP_vkDestroyFence:
                return make_reply(
                    handle_simple_destroy<VulkanResourceTable::FenceEntry>(
                        reader, svc, table,
                        [this](uint64_t id) { return table.find_fence(id); },
                        [this](uint64_t id) { return table.erase_fence(id); },
                        vk->vkDestroyFence),
                    serial);
            case QIV_VK_OP_vkResetFences:
                return make_reply(handle_reset_fences(reader, table_lock), serial);
            case QIV_VK_OP_vkGetFenceStatus:
                return make_reply(handle_get_fence_status(reader), serial);
            case QIV_VK_OP_vkWaitForFences:
                return make_reply(handle_wait_for_fences(reader), serial);
            case QIV_VK_OP_vkCreateSemaphore:
                return handle_create_semaphore(reader, serial);
            case QIV_VK_OP_vkDestroySemaphore:
                return make_reply(
                    handle_simple_destroy<VulkanResourceTable::SemaphoreEntry>(
                        reader, svc, table,
                        [this](uint64_t id) { return table.find_semaphore(id); },
                        [this](uint64_t id) { return table.erase_semaphore(id); },
                        vk->vkDestroySemaphore),
                    serial);
            case QIV_VK_OP_vkGetSemaphoreCounterValue:
            case QIV_VK_OP_vkGetSemaphoreCounterValueKHR:
                return handle_get_semaphore_counter_value(reader, serial);
            case QIV_VK_OP_vkWaitSemaphores:
            case QIV_VK_OP_vkWaitSemaphoresKHR:
                return make_reply(handle_wait_semaphores(reader), serial);
            case QIV_VK_OP_vkSignalSemaphore:
            case QIV_VK_OP_vkSignalSemaphoreKHR:
                return make_reply(handle_signal_semaphore(reader, table_lock), serial);
            case QIV_VK_OP_vkCreateEvent:
                return handle_create_event(reader, serial);
            case QIV_VK_OP_vkDestroyEvent:
                return make_reply(
                    handle_simple_destroy<VulkanResourceTable::EventEntry>(
                        reader, svc, table,
                        [this](uint64_t id) { return table.find_event(id); },
                        [this](uint64_t id) { return table.erase_event(id); },
                        vk->vkDestroyEvent),
                    serial);
            case QIV_VK_OP_vkSetEvent:
                return make_reply(handle_event_op(reader, table_lock, vk->vkSetEvent, true, false), serial);
            case QIV_VK_OP_vkResetEvent:
                return make_reply(handle_event_op(reader, table_lock, vk->vkResetEvent, false, true), serial);
            case QIV_VK_OP_vkGetEventStatus:
                return make_reply(handle_event_op(reader, table_lock, vk->vkGetEventStatus, false, false), serial);
            case QIV_VK_OP_vkCreateQueryPool:
                return handle_create_query_pool(reader, serial);
            case QIV_VK_OP_vkDestroyQueryPool:
                return make_reply(
                    handle_simple_destroy<VulkanResourceTable::QueryPoolEntry>(
                        reader, svc, table,
                        [this](uint64_t id) { return table.find_query_pool(id); },
                        [this](uint64_t id) { return table.erase_query_pool(id); },
                        vk->vkDestroyQueryPool),
                    serial);
            case QIV_VK_OP_vkGetQueryPoolResults:
                return handle_get_query_pool_results(reader, table_lock, serial);
            case QIV_VK_OP_vkResetQueryPool:
                return make_reply(handle_reset_query_pool(reader, table_lock), serial);
            case QIV_VK_OP_QIV_CMD_BUFFER_BLOB:
                return make_reply(handle_cmd_buffer_blob(table, table_lock, reader), serial);
            case QIV_VK_OP_vkQueueSubmit:
                return make_reply(handle_queue_submit(table, table_lock, reader, hdr.sync_id), serial);
            case QIV_VK_OP_vkQueueSubmit2:
            case QIV_VK_OP_vkQueueSubmit2KHR:
                return make_reply(handle_queue_submit2(table, table_lock, reader, hdr.sync_id), serial);
            case QIV_VK_OP_QIV_SIGNAL_RELEASE_ANDROID_IMAGE:
                return make_reply(
                    handle_signal_release_android_image(table, table_lock, reader, hdr.sync_id), serial);
            case QIV_VK_OP_QIV_ACQUIRE_ANDROID_IMAGE:
                return make_reply(
                    handle_acquire_android_image(table, table_lock, reader, hdr.sync_id), serial);
            default:
                out_supported = false;
                return make_reply(VK_ERROR_EXTENSION_NOT_PRESENT, serial);
        }
    }

private:
    using DescriptorSet = VulkanResourceTable::DescriptorSetEntry;
    using DescriptorSlot = VulkanResourceTable::DescriptorSlotResources;
    using DescriptorSlots = VulkanResourceTable::DescriptorSlots;

    static uint64_t descriptor_slot_key(uint32_t binding, uint32_t index) noexcept {
        return (static_cast<uint64_t>(binding) << 32u) | index;
    }

    // Vulkan performs writes first, then copies. Prepare the same sequence before
    // calling the driver, and publish all destination sets only after the call.
    struct DescriptorUpdates {
        VulkanResourceTable& table;
        std::unordered_map<DescriptorSet*, DescriptorSlots> slots_by_set;

        explicit DescriptorUpdates(VulkanResourceTable& resource_table) : table(resource_table) {}

        DescriptorSlots& update(DescriptorSet& set) {
            return slots_by_set.try_emplace(&set, set.slots).first->second;
        }

        const DescriptorSlots& current(DescriptorSet& set) const {
            const auto found = slots_by_set.find(&set);
            return found == slots_by_set.end() ? set.slots : found->second;
        }

        void write(DescriptorSet& set, uint64_t key, const DescriptorSlot& refs) {
            auto& slots = update(set);
            if (refs.sampler_id == 0ULL && refs.image_view_id == 0ULL &&
                refs.buffer_id == 0ULL && refs.buffer_view_id == 0ULL) {
                slots.erase(key);
                return;
            }
            slots.insert_or_assign(key, refs);
        }

        void copy(DescriptorSet& src, DescriptorSet& dst, const VkCopyDescriptorSet& copy) {
            const uint64_t src_start = descriptor_slot_key(copy.srcBinding, copy.srcArrayElement);
            const uint64_t dst_start = descriptor_slot_key(copy.dstBinding, copy.dstArrayElement);
            const auto& src_binding = src.layout_def->bindings.at(copy.srcBinding);
            const auto& dst_binding = dst.layout_def->bindings.at(copy.dstBinding);
            const auto& source = current(src);
            std::vector<std::pair<uint64_t, DescriptorSlot>> copied;
            for (auto it = source.lower_bound(src_start);
                 it != source.end() && it->first < src_start + copy.descriptorCount; ++it) {
                copied.emplace_back(dst_start + (it->first - src_start), it->second);
            }

            auto& target = update(dst);
            auto it = target.lower_bound(dst_start);
            while (it != target.end() && it->first < dst_start + copy.descriptorCount) {
                it = target.erase(it);
            }
            for (const auto& [key, source_refs] : copied) {
                DescriptorSlot refs = source_refs;
                if (!dst_binding.immutable_sampler_ids.empty()) {
                    refs.sampler_id = 0ULL;
                }
                write(dst, key, refs);
            }
            if (!src_binding.immutable_sampler_ids.empty() && dst_binding.immutable_sampler_ids.empty()) {
                for (uint32_t i = 0u; i < copy.descriptorCount; ++i) {
                    const uint64_t key = dst_start + i;
                    const auto found = target.find(key);
                    DescriptorSlot refs = found == target.end() ? DescriptorSlot{} : found->second;
                    refs.sampler_id = src_binding.immutable_sampler_ids[copy.srcArrayElement + i];
                    write(dst, key, refs);
                }
            }
        }

        void commit() noexcept {
            for (auto& [set, slots] : slots_by_set) {
                table.commit_descriptor_slots(*set, std::move(slots));
            }
        }
    };

    VkResult handle_destroy_buffer(VkWireReader& reader) {
        uint64_t buf_id = 0ULL;
        if (!reader.read_pod(buf_id) || !reader.at_end()) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        if (buf_id == 0ULL) {
            return VK_SUCCESS;
        }
        auto* buf = table.find_buffer(buf_id);
        if (buf == nullptr) {
            return VK_ERROR_UNKNOWN;
        }
        if (buf->pending_destroy) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        if (buf->view_ref_count > 0u) {
            buf->pending_destroy = true;
            return VK_SUCCESS;
        }
        table.finalize_destroy_buffer(buf_id);
        return VK_SUCCESS;
    }

    VkResult handle_destroy_buffer_view(VkWireReader& reader) {
        uint64_t bv_id = 0ULL;
        if (!reader.read_pod(bv_id) || !reader.at_end()) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        if (bv_id == 0ULL) {
            return VK_SUCCESS;
        }
        if (table.find_buffer_view(bv_id) == nullptr) {
            return VK_ERROR_UNKNOWN;
        }
        table.finalize_destroy_buffer_view(bv_id);
        return VK_SUCCESS;
    }

    VkResult handle_destroy_image_view(VkWireReader& reader) {
        uint64_t iv_id = 0ULL;
        if (!reader.read_pod(iv_id) || !reader.at_end()) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        if (iv_id == 0ULL) {
            return VK_SUCCESS;
        }
        auto* iv = table.find_image_view(iv_id);
        if (iv == nullptr) {
            return VK_ERROR_UNKNOWN;
        }
        if (iv->pending_destroy) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        if (iv->fb_ref_count > 0u) {
            iv->pending_destroy = true;
            return VK_SUCCESS;
        }
        table.finalize_destroy_image_view(iv_id);
        return VK_SUCCESS;
    }

    VkResult handle_destroy_framebuffer(VkWireReader& reader) {
        uint64_t fb_id = 0ULL;
        if (!reader.read_pod(fb_id) || !reader.at_end()) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        if (fb_id == 0ULL) {
            return VK_SUCCESS;
        }
        if (table.find_framebuffer(fb_id) == nullptr) {
            return VK_ERROR_UNKNOWN;
        }
        table.finalize_destroy_framebuffer(fb_id);
        return VK_SUCCESS;
    }

    std::vector<uint8_t> handle_create_buffer(VkWireReader& reader, uint64_t serial) {
        uint32_t flags = 0u;
        uint32_t usage = 0u;
        uint64_t size = 0ULL;
        uint32_t sharing_mode = 0u;
        uint32_t qf_count = 0u;
        if (!reader.read_pod(flags) || !reader.read_pod(usage) || !reader.read_pod(size) ||
            !reader.read_pod(sharing_mode) || !reader.read_pod(qf_count)) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }
        if (qf_count > kMaxQueueFamilies) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }
        for (uint32_t i = 0u; i < qf_count; ++i) {
            uint32_t qf = 0u;
            if (!reader.read_pod(qf)) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
        }
        const auto& svc = table.services();
        const uint32_t allowed_usage =
            kAllowedBufferUsageBits |
            (svc.bda_enabled ? static_cast<uint32_t>(VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT) : 0u);
        if (!reader.at_end() || size == 0ULL || usage == 0u ||
            flags != 0u ||
            (usage & ~allowed_usage) != 0u ||
            (sharing_mode != static_cast<uint32_t>(VK_SHARING_MODE_EXCLUSIVE) &&
             sharing_mode != static_cast<uint32_t>(VK_SHARING_MODE_CONCURRENT))) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }
        if (svc.max_buffer_size != 0ULL && size > svc.max_buffer_size) {
            return make_reply(VK_ERROR_OUT_OF_DEVICE_MEMORY, serial);
        }
        if (!table.can_allocate_buffer()) {
            return make_reply(VK_ERROR_OUT_OF_DEVICE_MEMORY, serial);
        }
        VulkanHandleReservation allocation(table.live_counters(), 1u);
        if (!allocation) {
            return make_reply(VK_ERROR_OUT_OF_DEVICE_MEMORY, serial);
        }

        VkBufferCreateInfo ci{};
        ci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        ci.flags = static_cast<VkBufferCreateFlags>(flags);
        ci.size = size;
        ci.usage = static_cast<VkBufferUsageFlags>(usage);
        ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

        VkBuffer buf = VK_NULL_HANDLE;
        const VkResult res = svc.vk->vkCreateBuffer(svc.device, &ci, nullptr, &buf);
        if (res != VK_SUCCESS || buf == VK_NULL_HANDLE) {
            return make_reply((res != VK_SUCCESS) ? res : VK_ERROR_OUT_OF_DEVICE_MEMORY, serial);
        }
        VkMemoryRequirements reqs{};
        svc.vk->vkGetBufferMemoryRequirements(svc.device, buf, &reqs);

        VulkanResourceTable::BufferEntry buf_entry{};
        buf_entry.handle = buf;
        buf_entry.size = size;
        buf_entry.usage = usage;
        buf_entry.host_memory_type_bits = reqs.memoryTypeBits;
        buf_entry.mem_req_size = (reqs.size > 0ULL) ? reqs.size : size;
        buf_entry.mem_req_alignment = (reqs.alignment > 0ULL) ? reqs.alignment : 1ULL;
        const uint64_t id = table.add_buffer(allocation, buf_entry);
        VkWireWriter rw;
        (void)rw.write_pod(id);
        return rw.finish_reply(VK_SUCCESS, serial);
    }

    std::vector<uint8_t> handle_get_buffer_memory_requirements(VkWireReader& reader, uint64_t serial) {
        uint64_t buffer_id = 0ULL;
        if (!reader.read_pod(buffer_id) || !reader.at_end()) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }
        auto* buf = table.find_buffer(buffer_id);
        if (buf == nullptr || buf->handle == VK_NULL_HANDLE) {
            return make_reply(VK_ERROR_UNKNOWN, serial);
        }
        if (buf->pending_destroy) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }
        const auto& svc = table.services();
        VkMemoryRequirements2 reqs2{};
        reqs2.sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2;
        VkMemoryDedicatedRequirements ded_reqs{};
        ded_reqs.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS;
        auto get_reqs2 = (svc.vk->vkGetBufferMemoryRequirements2 != nullptr)
                             ? svc.vk->vkGetBufferMemoryRequirements2
                             : svc.vk->vkGetBufferMemoryRequirements2KHR;
        if (get_reqs2 != nullptr) {
            reqs2.pNext = &ded_reqs;
            VkBufferMemoryRequirementsInfo2 info{};
            info.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_REQUIREMENTS_INFO_2;
            info.buffer = buf->handle;
            get_reqs2(svc.device, &info, &reqs2);
        } else {
            svc.vk->vkGetBufferMemoryRequirements(svc.device, buf->handle, &reqs2.memoryRequirements);
        }
        buf->host_memory_type_bits = reqs2.memoryRequirements.memoryTypeBits;
        if (reqs2.memoryRequirements.size > 0ULL) {
            buf->mem_req_size = reqs2.memoryRequirements.size;
        }
        if (reqs2.memoryRequirements.alignment > 0ULL) {
            buf->mem_req_alignment = reqs2.memoryRequirements.alignment;
        }

        VkWireWriter rw;
        (void)rw.write_pod<uint64_t>(reqs2.memoryRequirements.size);
        (void)rw.write_pod<uint64_t>(reqs2.memoryRequirements.alignment);
        (void)rw.write_pod<uint32_t>(map_host_mem_bits_to_guest(svc, reqs2.memoryRequirements.memoryTypeBits));
        (void)rw.write_pod<uint32_t>(ded_reqs.prefersDedicatedAllocation == VK_TRUE ? 1u : 0u);
        (void)rw.write_pod<uint32_t>(ded_reqs.requiresDedicatedAllocation == VK_TRUE ? 1u : 0u);
        (void)rw.write_pod<uint32_t>(0u);
        return rw.finish_reply(VK_SUCCESS, serial);
    }

    std::vector<uint8_t> handle_get_buffer_device_address(VkWireReader& reader, uint64_t serial) {
        uint64_t buffer_id = 0ULL;
        if (!reader.read_pod(buffer_id) || !reader.at_end()) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }
        const auto& svc = table.services();
        if (!svc.bda_enabled || svc.vkGetBufferDeviceAddress == nullptr) {
            return make_reply(VK_ERROR_FEATURE_NOT_PRESENT, serial);
        }
        const auto* buf = table.find_buffer(buffer_id);
        if (buf == nullptr || buf->handle == VK_NULL_HANDLE) {
            return make_reply(VK_ERROR_UNKNOWN, serial);
        }
        if (buf->pending_destroy ||
            (buf->usage & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT) == 0u ||
            buf->bound_memory_id == 0ULL) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }
        const auto* mem = table.find_memory(buf->bound_memory_id);
        if (mem == nullptr || mem->handle == VK_NULL_HANDLE || !mem->device_address_enabled) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }
        VkBufferDeviceAddressInfo info{};
        info.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO;
        info.buffer = buf->handle;
        const VkDeviceAddress addr = svc.vkGetBufferDeviceAddress(svc.device, &info);
        VkWireWriter rw;
        (void)rw.write_pod<uint64_t>(static_cast<uint64_t>(addr));
        return rw.finish_reply(VK_SUCCESS, serial);
    }

    std::vector<uint8_t> handle_create_buffer_view(VkWireReader& reader, uint64_t serial) {
        uint32_t flags = 0u;
        uint32_t format = 0u;
        uint64_t buffer_id = 0ULL;
        uint64_t offset = 0ULL;
        uint64_t range = 0ULL;
        if (!reader.read_pod(flags) || !reader.read_pod(format) || !reader.read_pod(buffer_id) ||
            !reader.read_pod(offset) || !reader.read_pod(range) || !reader.at_end()) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }
        auto* buf = table.find_buffer(buffer_id);
        if (buf == nullptr || buf->handle == VK_NULL_HANDLE) {
            return make_reply(VK_ERROR_UNKNOWN, serial);
        }
        if (buf->pending_destroy || flags != 0u || !is_valid_core_vk_format(format)) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }
        const uint32_t texel_bytes = uncompressed_color_texel_bytes(format);
        if (texel_bytes == 0u || offset >= buf->size || (offset % texel_bytes) != 0ULL) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }
        if (range != VK_WHOLE_SIZE) {
            if (range == 0ULL || range > buf->size - offset || (range % texel_bytes) != 0ULL) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
        } else if (buf->size - offset < texel_bytes) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }
        const auto& svc = table.services();
        if (svc.has_device_limits) {
            const uint64_t align = svc.device_limits.minTexelBufferOffsetAlignment;
            if (align > 1ULL && (offset % align) != 0ULL) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
            const uint64_t eff_range = (range == VK_WHOLE_SIZE) ? (buf->size - offset) : range;
            if ((eff_range / texel_bytes) > svc.device_limits.maxTexelBufferElements) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
        }
        if (svc.physical_device != VK_NULL_HANDLE) {
            const bool has_uniform_texel =
                (buf->usage & static_cast<uint32_t>(VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT)) != 0u;
            const bool has_storage_texel =
                (buf->usage & static_cast<uint32_t>(VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT)) != 0u;
            if (!has_uniform_texel && !has_storage_texel) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
            if (buf->bound_memory_id == 0ULL ||
                !VulkanResourceTable::is_memory_usable(table.find_memory(buf->bound_memory_id))) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
            if (svc.vk->vkGetPhysicalDeviceFormatProperties != nullptr) {
                VkFormatProperties fp{};
                svc.vk->vkGetPhysicalDeviceFormatProperties(
                    svc.physical_device, static_cast<VkFormat>(format), &fp);
                if (has_uniform_texel &&
                    (fp.bufferFeatures & VK_FORMAT_FEATURE_UNIFORM_TEXEL_BUFFER_BIT) == 0u) {
                    return make_reply(VK_ERROR_FORMAT_NOT_SUPPORTED, serial);
                }
                if (has_storage_texel &&
                    (fp.bufferFeatures & VK_FORMAT_FEATURE_STORAGE_TEXEL_BUFFER_BIT) == 0u) {
                    return make_reply(VK_ERROR_FORMAT_NOT_SUPPORTED, serial);
                }
            }
        }
        if (!table.can_allocate_buffer_view()) {
            return make_reply(VK_ERROR_OUT_OF_DEVICE_MEMORY, serial);
        }
        VulkanHandleReservation allocation(table.live_counters(), 1u);
        if (!allocation) {
            return make_reply(VK_ERROR_OUT_OF_DEVICE_MEMORY, serial);
        }
        VkBufferViewCreateInfo ci{};
        ci.sType = VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO;
        ci.flags = static_cast<VkBufferViewCreateFlags>(flags);
        ci.buffer = buf->handle;
        ci.format = static_cast<VkFormat>(format);
        ci.offset = offset;
        ci.range = range;
        VkBufferView view = VK_NULL_HANDLE;
        const VkResult res = svc.vk->vkCreateBufferView(svc.device, &ci, nullptr, &view);
        if (res != VK_SUCCESS || view == VK_NULL_HANDLE) {
            return make_reply((res != VK_SUCCESS) ? res : VK_ERROR_OUT_OF_DEVICE_MEMORY, serial);
        }
        const uint64_t id = table.add_buffer_view(allocation, VulkanResourceTable::BufferViewEntry{
            .handle = view,
            .buffer_id = buffer_id,
        });
        ++buf->view_ref_count;
        VkWireWriter rw;
        (void)rw.write_pod(id);
        return rw.finish_reply(VK_SUCCESS, serial);
    }

    std::vector<uint8_t> handle_create_image(VkWireReader& reader, uint64_t serial) {
        uint32_t flags = 0u;
        uint32_t image_type = 0u;
        uint32_t format = 0u;
        uint32_t width = 0u;
        uint32_t height = 0u;
        uint32_t depth = 0u;
        uint32_t mip_levels = 0u;
        uint32_t array_layers = 0u;
        uint32_t samples = 0u;
        uint32_t tiling = 0u;
        uint32_t usage = 0u;
        uint32_t sharing_mode = 0u;
        uint32_t initial_layout = 0u;
        uint32_t qf_count = 0u;
        if (!reader.read_pod(flags) || !reader.read_pod(image_type) || !reader.read_pod(format) ||
            !reader.read_pod(width) || !reader.read_pod(height) || !reader.read_pod(depth) ||
            !reader.read_pod(mip_levels) || !reader.read_pod(array_layers) || !reader.read_pod(samples) ||
            !reader.read_pod(tiling) || !reader.read_pod(usage) || !reader.read_pod(sharing_mode) ||
            !reader.read_pod(initial_layout) || !reader.read_pod(qf_count)) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }
        if (qf_count > kMaxQueueFamilies) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }
        for (uint32_t i = 0u; i < qf_count; ++i) {
            uint32_t qf = 0u;
            if (!reader.read_pod(qf)) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
        }
        if (!reader.at_end() || width == 0u || height == 0u || depth == 0u ||
            mip_levels == 0u || array_layers == 0u || usage == 0u ||
            (flags & ~kAllowedImageCreateFlags) != 0u ||
            image_type > static_cast<uint32_t>(VK_IMAGE_TYPE_3D) ||
            !is_valid_core_vk_format(format) ||
            !is_valid_single_sample_count(samples) ||
            (tiling != static_cast<uint32_t>(VK_IMAGE_TILING_OPTIMAL) &&
             tiling != static_cast<uint32_t>(VK_IMAGE_TILING_LINEAR)) ||
            (usage & ~kAllowedImageUsageBits) != 0u ||
            (sharing_mode != static_cast<uint32_t>(VK_SHARING_MODE_EXCLUSIVE) &&
             sharing_mode != static_cast<uint32_t>(VK_SHARING_MODE_CONCURRENT)) ||
            (initial_layout != static_cast<uint32_t>(VK_IMAGE_LAYOUT_UNDEFINED) &&
             initial_layout != static_cast<uint32_t>(VK_IMAGE_LAYOUT_PREINITIALIZED))) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }
        if ((usage & static_cast<uint32_t>(VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT)) != 0u) {
            constexpr uint32_t kTransientAllowed =
                VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT |
                VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT |
                VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT;
            constexpr uint32_t kTransientNeedsOne =
                VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT |
                VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT;
            if ((usage & ~kTransientAllowed) != 0u || (usage & kTransientNeedsOne) == 0u) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
        }
        if ((image_type == static_cast<uint32_t>(VK_IMAGE_TYPE_1D) && (height != 1u || depth != 1u)) ||
            (image_type == static_cast<uint32_t>(VK_IMAGE_TYPE_2D) && depth != 1u) ||
            (image_type == static_cast<uint32_t>(VK_IMAGE_TYPE_3D) && array_layers != 1u)) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }
        if ((flags & static_cast<uint32_t>(VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT)) != 0u &&
            (image_type != static_cast<uint32_t>(VK_IMAGE_TYPE_2D) ||
             width != height || array_layers < 6u)) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }
        if ((flags & static_cast<uint32_t>(VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT)) != 0u &&
            image_type != static_cast<uint32_t>(VK_IMAGE_TYPE_3D)) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }
        if ((flags & static_cast<uint32_t>(VK_IMAGE_CREATE_BLOCK_TEXEL_VIEW_COMPATIBLE_BIT)) != 0u &&
            ((flags & static_cast<uint32_t>(VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT)) == 0u ||
             !is_compressed_core_vk_format(format))) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }
        if (samples != static_cast<uint32_t>(VK_SAMPLE_COUNT_1_BIT) &&
            (image_type != static_cast<uint32_t>(VK_IMAGE_TYPE_2D) ||
             tiling != static_cast<uint32_t>(VK_IMAGE_TILING_OPTIMAL) ||
             mip_levels != 1u ||
             (flags & static_cast<uint32_t>(VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT)) != 0u)) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }
        const uint32_t max_dim = std::max({width, height, depth});
        const uint32_t max_mips = static_cast<uint32_t>(std::bit_width(max_dim));
        if (mip_levels > max_mips) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }
        if (!table.can_allocate_image()) {
            return make_reply(VK_ERROR_OUT_OF_DEVICE_MEMORY, serial);
        }
        VulkanHandleReservation allocation(table.live_counters(), 1u);
        if (!allocation) {
            return make_reply(VK_ERROR_OUT_OF_DEVICE_MEMORY, serial);
        }

        const auto& svc = table.services();
        uint32_t host_format = format;
        bool is_transcoded = false;
        uint32_t effective_usage = usage;

        const bool needs_etc2_transcode = is_etc2_or_eac_format(format) && !svc.host_native_etc2;
        const bool needs_astc_transcode = is_astc_ldr_format(format) && !svc.host_native_astc_ldr;
        if (needs_etc2_transcode || needs_astc_transcode) {
#ifdef _WIN32
            if (svc.transcoder == nullptr ||
                (flags & static_cast<uint32_t>(VK_IMAGE_CREATE_BLOCK_TEXEL_VIEW_COMPATIBLE_BIT)) != 0u ||
                tiling != static_cast<uint32_t>(VK_IMAGE_TILING_OPTIMAL) ||
                image_type != static_cast<uint32_t>(VK_IMAGE_TYPE_2D) ||
                width > TextureTranscoder::kMaxDimension ||
                height > TextureTranscoder::kMaxDimension) {
                return make_reply(VK_ERROR_FORMAT_NOT_SUPPORTED, serial);
            }
            if (!map_transcoded_format(format, host_format)) {
                return make_reply(VK_ERROR_FORMAT_NOT_SUPPORTED, serial);
            }
            effective_usage |= static_cast<uint32_t>(VK_IMAGE_USAGE_TRANSFER_DST_BIT);
            is_transcoded = true;
#else
            return make_reply(VK_ERROR_FORMAT_NOT_SUPPORTED, serial);
#endif
        }
        const bool fmt_is_ds = is_depth_or_stencil_format(host_format);
        if ((fmt_is_ds && (effective_usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) != 0u) ||
            (!fmt_is_ds && (effective_usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT) != 0u)) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }
        if (svc.physical_device != VK_NULL_HANDLE) {
            const uint64_t fbits = svc.host_caps.feature_bits;
            if (samples != static_cast<uint32_t>(VK_SAMPLE_COUNT_1_BIT) &&
                (effective_usage & static_cast<uint32_t>(VK_IMAGE_USAGE_STORAGE_BIT)) != 0u &&
                (fbits & kVkFeatShaderStorageImageMultisample) == 0ULL) {
                return make_reply(VK_ERROR_FEATURE_NOT_PRESENT, serial);
            }
            if (is_etc2_or_eac_format(host_format) && (fbits & kVkFeatTextureCompressionETC2) == 0ULL) {
                return make_reply(VK_ERROR_FEATURE_NOT_PRESENT, serial);
            }
            if (is_astc_ldr_format(host_format) && (fbits & kVkFeatTextureCompressionASTC_LDR) == 0ULL) {
                return make_reply(VK_ERROR_FEATURE_NOT_PRESENT, serial);
            }
            if (host_format >= static_cast<uint32_t>(VK_FORMAT_BC1_RGB_UNORM_BLOCK) &&
                host_format <= static_cast<uint32_t>(VK_FORMAT_BC7_SRGB_BLOCK) &&
                (fbits & kVkFeatTextureCompressionBC) == 0ULL) {
                return make_reply(VK_ERROR_FEATURE_NOT_PRESENT, serial);
            }
        }
        if (svc.physical_device != VK_NULL_HANDLE &&
            svc.vk->vkGetPhysicalDeviceImageFormatProperties != nullptr) {
            VkImageFormatProperties ifp{};
            const VkResult qres = svc.vk->vkGetPhysicalDeviceImageFormatProperties(
                svc.physical_device,
                static_cast<VkFormat>(host_format),
                static_cast<VkImageType>(image_type),
                static_cast<VkImageTiling>(tiling),
                static_cast<VkImageUsageFlags>(effective_usage),
                static_cast<VkImageCreateFlags>(flags),
                &ifp);
            if (qres != VK_SUCCESS ||
                width > ifp.maxExtent.width ||
                height > ifp.maxExtent.height ||
                depth > ifp.maxExtent.depth ||
                mip_levels > ifp.maxMipLevels ||
                array_layers > ifp.maxArrayLayers ||
                (ifp.sampleCounts & static_cast<VkSampleCountFlags>(samples)) == 0u) {
                return make_reply(VK_ERROR_FORMAT_NOT_SUPPORTED, serial);
            }
        }

        VkImageCreateInfo ci{};
        ci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        ci.flags = static_cast<VkImageCreateFlags>(flags);
        ci.imageType = static_cast<VkImageType>(image_type);
        ci.format = static_cast<VkFormat>(host_format);
        ci.extent = {width, height, depth};
        ci.mipLevels = mip_levels;
        ci.arrayLayers = array_layers;
        ci.samples = static_cast<VkSampleCountFlagBits>(samples);
        ci.tiling = static_cast<VkImageTiling>(tiling);
        ci.usage = static_cast<VkImageUsageFlags>(effective_usage);
        ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        ci.initialLayout = static_cast<VkImageLayout>(initial_layout);

        VkImage img = VK_NULL_HANDLE;
        const VkResult res = svc.vk->vkCreateImage(svc.device, &ci, nullptr, &img);
        if (res != VK_SUCCESS || img == VK_NULL_HANDLE) {
            return make_reply((res != VK_SUCCESS) ? res : VK_ERROR_OUT_OF_DEVICE_MEMORY, serial);
        }
        VkMemoryRequirements reqs{};
        svc.vk->vkGetImageMemoryRequirements(svc.device, img, &reqs);

        const uint64_t id = table.add_image(allocation, VulkanResourceTable::ImageEntry{
            .handle = img,
            .width = width,
            .height = height,
            .depth = depth,
            .mip_levels = mip_levels,
            .array_layers = array_layers,
            .guest_format = format,
            .host_format = host_format,
            .host_memory_type_bits = reqs.memoryTypeBits,
            .mem_req_size = reqs.size,
            .mem_req_alignment = (reqs.alignment > 0ULL) ? reqs.alignment : 1ULL,
            .is_swapchain_image = false,
            .is_transcoded = is_transcoded,
            .image_type = image_type,
            .samples = samples,
            .tiling = tiling,
            .usage = effective_usage,
            .flags = flags,
            .initial_layout = initial_layout,
            .current_layout = initial_layout,
            .subresource_layouts = {},
        });
        if (is_transcoded) {
            table.set_transcoded_image(id, TranscodedImageInfo{
                .guest_vk_format = format,
                .host_vk_format = host_format,
                .width = width,
                .height = height,
                .depth = depth,
                .mip_levels = mip_levels,
                .array_layers = array_layers,
            });
        }
        VkWireWriter rw;
        (void)rw.write_pod(id);
        (void)rw.write_pod<uint32_t>(host_format);
        (void)rw.write_pod<uint32_t>(is_transcoded ? 1u : 0u);
        return rw.finish_reply(VK_SUCCESS, serial);
    }

    VkResult handle_destroy_image(VkWireReader& reader) {
        uint64_t image_id = 0ULL;
        if (!reader.read_pod(image_id) || !reader.at_end()) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        if (image_id == 0ULL) {
            return VK_SUCCESS;
        }
        auto* img = table.find_image(image_id);
        if (img == nullptr) {
            return VK_ERROR_UNKNOWN;
        }
        if (img->pending_destroy) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        if (img->view_ref_count > 0u) {
            img->pending_destroy = true;
            return VK_SUCCESS;
        }
        table.finalize_destroy_image(image_id);
        return VK_SUCCESS;
    }

    std::vector<uint8_t> handle_get_image_memory_requirements(VkWireReader& reader, uint64_t serial) {
        uint64_t image_id = 0ULL;
        if (!reader.read_pod(image_id) || !reader.at_end()) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }
        auto* img = table.find_image(image_id);
        if (img == nullptr || img->handle == VK_NULL_HANDLE) {
            return make_reply(VK_ERROR_UNKNOWN, serial);
        }
        if (img->pending_destroy) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }
        const auto& svc = table.services();
        VkMemoryRequirements2 reqs2{};
        reqs2.sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2;
        VkMemoryDedicatedRequirements ded_reqs{};
        ded_reqs.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS;
        auto get_reqs2 = (svc.vk->vkGetImageMemoryRequirements2 != nullptr)
                             ? svc.vk->vkGetImageMemoryRequirements2
                             : svc.vk->vkGetImageMemoryRequirements2KHR;
        if (get_reqs2 != nullptr) {
            reqs2.pNext = &ded_reqs;
            VkImageMemoryRequirementsInfo2 info{};
            info.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2;
            info.image = img->handle;
            get_reqs2(svc.device, &info, &reqs2);
        } else {
            svc.vk->vkGetImageMemoryRequirements(svc.device, img->handle, &reqs2.memoryRequirements);
        }
        img->host_memory_type_bits = reqs2.memoryRequirements.memoryTypeBits;
        if (reqs2.memoryRequirements.size > 0ULL) {
            img->mem_req_size = reqs2.memoryRequirements.size;
        }
        if (reqs2.memoryRequirements.alignment > 0ULL) {
            img->mem_req_alignment = reqs2.memoryRequirements.alignment;
        }

        VkWireWriter rw;
        (void)rw.write_pod<uint64_t>(reqs2.memoryRequirements.size);
        (void)rw.write_pod<uint64_t>(reqs2.memoryRequirements.alignment);
        (void)rw.write_pod<uint32_t>(map_host_mem_bits_to_guest(svc, reqs2.memoryRequirements.memoryTypeBits));
        (void)rw.write_pod<uint32_t>(ded_reqs.prefersDedicatedAllocation == VK_TRUE ? 1u : 0u);
        (void)rw.write_pod<uint32_t>(ded_reqs.requiresDedicatedAllocation == VK_TRUE ? 1u : 0u);
        (void)rw.write_pod<uint32_t>(0u);
        return rw.finish_reply(VK_SUCCESS, serial);
    }

    std::vector<uint8_t> handle_bind_android_color_buffer(VkWireReader& reader, uint64_t serial) {
#ifndef _WIN32
        (void)reader;
        return make_reply(VK_ERROR_EXTENSION_NOT_PRESENT, serial);
#else
        uint32_t angle_cb_id = 0u;
        uint32_t guest_vk_format = 0u;
        uint32_t guest_usage = 0u;
        uint32_t reserved = 0u;
        ColorBufferToken token{};
        if (!reader.read_pod(angle_cb_id) || !reader.read_pod(guest_vk_format) ||
            !reader.read_pod(guest_usage) || !reader.read_pod(reserved) ||
            !reader.read_pod(token.bytes) || !reader.at_end()) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }
        const auto& svc = table.services();
        if (angle_cb_id == 0u || svc.angle_backend == nullptr || svc.ui_device == nullptr ||
            svc.vk->vkGetMemoryWin32HandlePropertiesKHR == nullptr) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }
        const ColorBufferAuthResult auth = svc.angle_backend->authorize_color_buffer(angle_cb_id, token);
        if (auth == ColorBufferAuthResult::NotFound) {
            // ColorBuffer already gone (normal resize race): recoverable, do not poison session.
            return make_reply(VK_ERROR_OUT_OF_DATE_KHR, serial);
        }
        if (auth != ColorBufferAuthResult::Ok) {
            table.mark_protocol_violation();
            return make_reply(VK_ERROR_INVALID_EXTERNAL_HANDLE, serial);
        }
        uint32_t width = 0u;
        uint32_t height = 0u;
        if (!svc.angle_backend->get_color_buffer_dimensions(angle_cb_id, width, height)) {
            return make_reply(VK_ERROR_OUT_OF_DATE_KHR, serial);
        }
        if (width == 0u || height == 0u || width > 8192u || height > 8192u) {
            return make_reply(VK_ERROR_INVALID_EXTERNAL_HANDLE, serial);
        }
        const BindAdmission admission = admit_color_buffer_bind(table, angle_cb_id, width, height);
        if (admission.kind == BindAdmission::Kind::UseExisting) {
            const auto* existing = table.find_swapchain_binding(admission.existing_image_id);
            const uint32_t out_w = (existing != nullptr) ? existing->width : width;
            const uint32_t out_h = (existing != nullptr) ? existing->height : height;
            VkWireWriter rw;
            (void)rw.write_pod(admission.existing_image_id);
            (void)rw.write_pod<uint32_t>(out_w);
            (void)rw.write_pod<uint32_t>(out_h);
            return rw.finish_reply(VK_SUCCESS, serial);
        }
        if (admission.kind == BindAdmission::Kind::Refuse) {
            return make_reply(admission.refuse_with, serial);
        }
        VulkanHandleReservation allocation(table.live_counters(), 2u);
        if (!allocation) {
            return make_reply(VK_ERROR_OUT_OF_DEVICE_MEMORY, serial);
        }
        if (!table.try_charge_swapchain_memory(admission.charge_bytes)) {
            return make_reply(VK_ERROR_OUT_OF_DEVICE_MEMORY, serial);
        }
        struct SwapchainMemChargeGuard {
            VulkanResourceTable* tbl = nullptr;
            uint64_t bytes = 0ULL;
            ~SwapchainMemChargeGuard() noexcept {
                if (tbl != nullptr) {
                    tbl->release_swapchain_memory(bytes);
                }
            }
            void release() noexcept { tbl = nullptr; }
        } mem_charge_guard{&table, admission.charge_bytes};

        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = width;
        desc.Height = height;
        desc.MipLevels = 1u;
        desc.ArraySize = 1u;
        desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.SampleDesc = {1u, 0u};
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;

        SwapchainBindingInfo binding{};
        binding.angle_cb_id = angle_cb_id;
        binding.width = width;
        binding.height = height;
        binding.guest_vk_format =
            (guest_vk_format != 0u) ? guest_vk_format : static_cast<uint32_t>(VK_FORMAT_R8G8B8A8_UNORM);
        binding.host_vk_format = static_cast<uint32_t>(VK_FORMAT_R8G8B8A8_UNORM);
        binding.charged_bytes = admission.charge_bytes;

        HRESULT hr = svc.ui_device->CreateTexture2D(&desc, nullptr, &binding.d3d_texture);
        if (FAILED(hr) || !binding.d3d_texture) {
            return make_reply(VK_ERROR_OUT_OF_DEVICE_MEMORY, serial);
        }
        hr = binding.d3d_texture.As(&binding.keyed_mutex);
        if (FAILED(hr) || !binding.keyed_mutex) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }
        Microsoft::WRL::ComPtr<IDXGIResource1> dxgi_res1;
        hr = binding.d3d_texture.As(&dxgi_res1);
        if (FAILED(hr) || !dxgi_res1) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }
        HANDLE nt_handle = nullptr;
        hr = dxgi_res1->CreateSharedHandle(
            nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &nt_handle);
        if (FAILED(hr) || nt_handle == nullptr) {
            return make_reply(VK_ERROR_INVALID_EXTERNAL_HANDLE, serial);
        }

        auto cleanup_partial = [&]() {
            if (nt_handle != nullptr) {
                CloseHandle(nt_handle);
                nt_handle = nullptr;
            }
            if (binding.vk_image != VK_NULL_HANDLE) {
                svc.vk->vkDestroyImage(svc.device, binding.vk_image, nullptr);
                binding.vk_image = VK_NULL_HANDLE;
            }
            if (binding.vk_memory != VK_NULL_HANDLE) {
                svc.vk->vkFreeMemory(svc.device, binding.vk_memory, nullptr);
                binding.vk_memory = VK_NULL_HANDLE;
            }
        };

        VkMemoryWin32HandlePropertiesKHR handle_props{};
        handle_props.sType = VK_STRUCTURE_TYPE_MEMORY_WIN32_HANDLE_PROPERTIES_KHR;
        VkResult res = svc.vk->vkGetMemoryWin32HandlePropertiesKHR(
            svc.device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT, nt_handle, &handle_props);
        if (res != VK_SUCCESS || handle_props.memoryTypeBits == 0u) {
            cleanup_partial();
            return make_reply((res != VK_SUCCESS) ? res : VK_ERROR_INVALID_EXTERNAL_HANDLE, serial);
        }

        VkExternalMemoryImageCreateInfo ext_img_ci{};
        ext_img_ci.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
        ext_img_ci.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT;

        const VkImageUsageFlags safe_guest_usage = static_cast<VkImageUsageFlags>(
            guest_usage & (VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                           VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                           VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT));
        VkImageCreateInfo img_ci{};
        img_ci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        img_ci.pNext = &ext_img_ci;
        img_ci.imageType = VK_IMAGE_TYPE_2D;
        img_ci.format = VK_FORMAT_R8G8B8A8_UNORM;
        img_ci.extent = {width, height, 1u};
        img_ci.mipLevels = 1u;
        img_ci.arrayLayers = 1u;
        img_ci.samples = VK_SAMPLE_COUNT_1_BIT;
        img_ci.tiling = VK_IMAGE_TILING_OPTIMAL;
        img_ci.usage = safe_guest_usage | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                       VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                       VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        img_ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        img_ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

        if (guest_vk_format == static_cast<uint32_t>(VK_FORMAT_R8G8B8A8_SRGB)) {
            img_ci.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
            res = svc.vk->vkCreateImage(svc.device, &img_ci, nullptr, &binding.vk_image);
            if (res != VK_SUCCESS || binding.vk_image == VK_NULL_HANDLE) {
                img_ci.flags = 0u;
                binding.vk_image = VK_NULL_HANDLE;
                res = svc.vk->vkCreateImage(svc.device, &img_ci, nullptr, &binding.vk_image);
            }
        } else {
            res = svc.vk->vkCreateImage(svc.device, &img_ci, nullptr, &binding.vk_image);
        }
        if (res != VK_SUCCESS || binding.vk_image == VK_NULL_HANDLE) {
            cleanup_partial();
            return make_reply((res != VK_SUCCESS) ? res : VK_ERROR_OUT_OF_DEVICE_MEMORY, serial);
        }

        VkMemoryRequirements mem_reqs{};
        svc.vk->vkGetImageMemoryRequirements(svc.device, binding.vk_image, &mem_reqs);
        const uint32_t valid_bits = mem_reqs.memoryTypeBits & handle_props.memoryTypeBits;
        uint32_t mem_type = UINT32_MAX;
        for (uint32_t i = 0u; i < svc.memory_properties.memoryTypeCount && i < 32u; ++i) {
            if ((valid_bits & (1u << i)) != 0u) {
                mem_type = i;
                break;
            }
        }
        if (mem_type == UINT32_MAX) {
            cleanup_partial();
            return make_reply(VK_ERROR_INVALID_EXTERNAL_HANDLE, serial);
        }

        VkMemoryDedicatedAllocateInfo ded_ai{};
        ded_ai.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
        ded_ai.image = binding.vk_image;

        VkImportMemoryWin32HandleInfoKHR import_ai{};
        import_ai.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR;
        import_ai.pNext = &ded_ai;
        import_ai.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT;
        import_ai.handle = nt_handle;

        VkMemoryAllocateInfo mem_ai{};
        mem_ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        mem_ai.pNext = &import_ai;
        mem_ai.allocationSize = mem_reqs.size;
        mem_ai.memoryTypeIndex = mem_type;

        res = svc.vk->vkAllocateMemory(svc.device, &mem_ai, nullptr, &binding.vk_memory);
        CloseHandle(nt_handle);
        nt_handle = nullptr;
        if (res != VK_SUCCESS || binding.vk_memory == VK_NULL_HANDLE) {
            cleanup_partial();
            return make_reply((res != VK_SUCCESS) ? res : VK_ERROR_OUT_OF_DEVICE_MEMORY, serial);
        }

        res = svc.vk->vkBindImageMemory(svc.device, binding.vk_image, binding.vk_memory, 0u);
        if (res != VK_SUCCESS) {
            cleanup_partial();
            return make_reply(res, serial);
        }

        allocation.commit();
        const uint64_t image_id = table.add_image(allocation, VulkanResourceTable::ImageEntry{
            .handle = binding.vk_image,
            .width = width,
            .height = height,
            .depth = 1u,
            .mip_levels = 1u,
            .array_layers = 1u,
            .guest_format = binding.guest_vk_format,
            .host_format = binding.host_vk_format,
            .host_memory_type_bits = mem_reqs.memoryTypeBits,
            .is_swapchain_image = true,
            .is_transcoded = false,
            .image_type = static_cast<uint32_t>(VK_IMAGE_TYPE_2D),
            .samples = static_cast<uint32_t>(VK_SAMPLE_COUNT_1_BIT),
            .tiling = static_cast<uint32_t>(VK_IMAGE_TILING_OPTIMAL),
            .usage = static_cast<uint32_t>(img_ci.usage),
            .flags = static_cast<uint32_t>(img_ci.flags),
            .initial_layout = static_cast<uint32_t>(VK_IMAGE_LAYOUT_UNDEFINED),
            .current_layout = static_cast<uint32_t>(VK_IMAGE_LAYOUT_UNDEFINED),
            .subresource_layouts = {},
        });
        table.set_swapchain_binding(image_id, std::move(binding));
        mem_charge_guard.release();

        VkWireWriter rw;
        (void)rw.write_pod(image_id);
        (void)rw.write_pod<uint32_t>(width);
        (void)rw.write_pod<uint32_t>(height);
        return rw.finish_reply(VK_SUCCESS, serial);
#endif
    }

    std::vector<uint8_t> handle_create_image_view(VkWireReader& reader, uint64_t serial) {
        uint32_t flags = 0u;
        uint64_t image_id = 0ULL;
        uint32_t view_type = 0u;
        uint32_t format = 0u;
        uint32_t swiz_r = 0u;
        uint32_t swiz_g = 0u;
        uint32_t swiz_b = 0u;
        uint32_t swiz_a = 0u;
        uint32_t aspect_mask = 0u;
        uint32_t base_mip = 0u;
        uint32_t level_count = 0u;
        uint32_t base_layer = 0u;
        uint32_t layer_count = 0u;
        uint32_t view_usage = 0u;
        if (!reader.read_pod(flags) || !reader.read_pod(image_id) || !reader.read_pod(view_type) ||
            !reader.read_pod(format) || !reader.read_pod(swiz_r) || !reader.read_pod(swiz_g) ||
            !reader.read_pod(swiz_b) || !reader.read_pod(swiz_a) || !reader.read_pod(aspect_mask) ||
            !reader.read_pod(base_mip) || !reader.read_pod(level_count) ||
            !reader.read_pod(base_layer) || !reader.read_pod(layer_count)) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }
        if (!reader.at_end()) {
            if (!reader.read_pod(view_usage) || !reader.at_end()) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
        }
        auto* img = table.find_image(image_id);
        if (img == nullptr || img->handle == VK_NULL_HANDLE) {
            return make_reply(VK_ERROR_UNKNOWN, serial);
        }
        if (img->pending_destroy || flags != 0u ||
            view_type > static_cast<uint32_t>(VK_IMAGE_VIEW_TYPE_CUBE_ARRAY) ||
            !is_valid_core_vk_format(format) ||
            swiz_r > static_cast<uint32_t>(VK_COMPONENT_SWIZZLE_A) ||
            swiz_g > static_cast<uint32_t>(VK_COMPONENT_SWIZZLE_A) ||
            swiz_b > static_cast<uint32_t>(VK_COMPONENT_SWIZZLE_A) ||
            swiz_a > static_cast<uint32_t>(VK_COMPONENT_SWIZZLE_A) ||
            aspect_mask == 0u ||
            base_mip >= img->mip_levels ||
            (level_count != VK_REMAINING_MIP_LEVELS &&
             (level_count == 0u || level_count > img->mip_levels - base_mip)) ||
            base_layer >= img->array_layers ||
            (layer_count != VK_REMAINING_ARRAY_LAYERS &&
             (layer_count == 0u || layer_count > img->array_layers - base_layer))) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }
        constexpr uint32_t kViewableUsageMask =
            VK_IMAGE_USAGE_SAMPLED_BIT |
            VK_IMAGE_USAGE_STORAGE_BIT |
            VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
            VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT |
            VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT;
        if ((img->usage & kViewableUsageMask) == 0u) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }
        if (view_usage != 0u &&
            ((view_usage & ~img->usage) != 0u || (view_usage & kViewableUsageMask) == 0u)) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }
        const uint32_t effective_usage = (view_usage != 0u) ? view_usage : img->usage;
        const uint32_t eff_levels =
            (level_count == VK_REMAINING_MIP_LEVELS) ? (img->mip_levels - base_mip) : level_count;
        const uint32_t eff_layers =
            (layer_count == VK_REMAINING_ARRAY_LAYERS) ? (img->array_layers - base_layer) : layer_count;
        const bool is_cube_compat =
            (img->flags & static_cast<uint32_t>(VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT)) != 0u;
        const bool is_2d_array_compat =
            (img->flags & static_cast<uint32_t>(VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT)) != 0u;
        bool view_compat = false;
        switch (static_cast<VkImageViewType>(view_type)) {
            case VK_IMAGE_VIEW_TYPE_1D:
                view_compat = (img->image_type == VK_IMAGE_TYPE_1D) && (eff_layers == 1u);
                break;
            case VK_IMAGE_VIEW_TYPE_1D_ARRAY:
                view_compat = (img->image_type == VK_IMAGE_TYPE_1D);
                break;
            case VK_IMAGE_VIEW_TYPE_2D:
                view_compat =
                    ((img->image_type == VK_IMAGE_TYPE_2D) ||
                     (img->image_type == VK_IMAGE_TYPE_3D && is_2d_array_compat)) &&
                    (eff_layers == 1u);
                break;
            case VK_IMAGE_VIEW_TYPE_2D_ARRAY:
                view_compat =
                    (img->image_type == VK_IMAGE_TYPE_2D) ||
                    (img->image_type == VK_IMAGE_TYPE_3D && is_2d_array_compat);
                break;
            case VK_IMAGE_VIEW_TYPE_CUBE:
                view_compat =
                    (img->image_type == VK_IMAGE_TYPE_2D) && is_cube_compat && (eff_layers == 6u);
                break;
            case VK_IMAGE_VIEW_TYPE_CUBE_ARRAY:
                view_compat =
                    (img->image_type == VK_IMAGE_TYPE_2D) && is_cube_compat &&
                    (eff_layers >= 6u) && ((eff_layers % 6u) == 0u);
                break;
            case VK_IMAGE_VIEW_TYPE_3D:
                view_compat = (img->image_type == VK_IMAGE_TYPE_3D) && (eff_layers == 1u);
                break;
            default:
                break;
        }
        if (!view_compat) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }
        const auto& svc = table.services();
        if (svc.physical_device != VK_NULL_HANDLE) {
            if (!img->is_swapchain_image &&
                (img->bound_memory_id == 0ULL ||
                 !VulkanResourceTable::is_memory_usable(table.find_memory(img->bound_memory_id)))) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
            if (view_type == static_cast<uint32_t>(VK_IMAGE_VIEW_TYPE_CUBE_ARRAY) &&
                (svc.host_caps.feature_bits & kVkFeatImageCubeArray) == 0ULL) {
                return make_reply(VK_ERROR_FEATURE_NOT_PRESENT, serial);
            }
        }
        if (!table.can_allocate_image_view()) {
            return make_reply(VK_ERROR_OUT_OF_DEVICE_MEMORY, serial);
        }
        VulkanHandleReservation allocation(table.live_counters(), 1u);
        if (!allocation) {
            return make_reply(VK_ERROR_OUT_OF_DEVICE_MEMORY, serial);
        }

        uint32_t host_view_format = format;
        if (img->is_transcoded) {
            if (format == img->guest_format) {
                host_view_format = img->host_format;
            } else {
                uint32_t remapped = 0u;
                if (map_transcoded_format(format, remapped)) {
                    host_view_format = remapped;
                }
            }
        } else if (img->is_swapchain_image &&
                   format == static_cast<uint32_t>(VK_FORMAT_R8G8B8A8_SRGB)) {
            // Keep R8G8B8A8_SRGB if mutable swapchain creation succeeded; otherwise host format handles it.
            host_view_format = format;
        }
        if (!img->is_swapchain_image && !img->is_transcoded && host_view_format != img->host_format) {
            const bool is_mutable =
                (img->flags & static_cast<uint32_t>(VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT)) != 0u;
            const bool is_block_texel =
                (img->flags & static_cast<uint32_t>(VK_IMAGE_CREATE_BLOCK_TEXEL_VIEW_COMPATIBLE_BIT)) != 0u;
            if (!is_mutable) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
            const bool img_compressed = is_compressed_core_vk_format(img->host_format);
            const bool view_compressed = is_compressed_core_vk_format(host_view_format);
            if (is_block_texel && img_compressed && !view_compressed) {
                const uint32_t view_bits = uncompressed_color_texel_bytes(host_view_format) * 8u;
                const uint32_t img_block_bits = compressed_vk_format_block_bits(img->host_format);
                if (view_bits == 0u || view_bits != img_block_bits) {
                    return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                }
            } else {
                const uint32_t img_cls = core_vk_format_compat_class(img->host_format);
                const uint32_t view_cls = core_vk_format_compat_class(host_view_format);
                if (img_cls == 0u || img_cls != view_cls) {
                    return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                }
            }
        }
        if ((img->flags & static_cast<uint32_t>(VK_IMAGE_CREATE_BLOCK_TEXEL_VIEW_COMPATIBLE_BIT)) != 0u &&
            !is_compressed_core_vk_format(host_view_format) &&
            (eff_levels != 1u || eff_layers != 1u)) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }
        if (is_depth_only_format(host_view_format)) {
            if (aspect_mask != static_cast<uint32_t>(VK_IMAGE_ASPECT_DEPTH_BIT)) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
        } else if (is_stencil_only_format(host_view_format)) {
            if (aspect_mask != static_cast<uint32_t>(VK_IMAGE_ASPECT_STENCIL_BIT)) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
        } else if (is_depth_stencil_combined_format(host_view_format)) {
            constexpr uint32_t kDsAspects = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
            if ((aspect_mask & ~kDsAspects) != 0u) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
        } else {
            if (aspect_mask != static_cast<uint32_t>(VK_IMAGE_ASPECT_COLOR_BIT)) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
        }

        if (svc.physical_device != VK_NULL_HANDLE &&
            svc.vk->vkGetPhysicalDeviceFormatProperties != nullptr &&
            !img->is_swapchain_image && !img->is_transcoded) {
            VkFormatProperties fp{};
            svc.vk->vkGetPhysicalDeviceFormatProperties(
                svc.physical_device, static_cast<VkFormat>(host_view_format), &fp);
            const VkFormatFeatureFlags feats =
                (img->tiling == static_cast<uint32_t>(VK_IMAGE_TILING_LINEAR))
                    ? fp.linearTilingFeatures
                    : fp.optimalTilingFeatures;
            const bool sampled_bad =
                ((effective_usage & VK_IMAGE_USAGE_SAMPLED_BIT) != 0u) &&
                ((feats & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) == 0u);
            const bool storage_bad =
                ((effective_usage & VK_IMAGE_USAGE_STORAGE_BIT) != 0u) &&
                ((feats & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) == 0u);
            const bool color_bad =
                ((effective_usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) != 0u) &&
                ((feats & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) == 0u);
            const bool ds_bad =
                ((effective_usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT) != 0u) &&
                ((feats & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) == 0u);
            const bool input_bad =
                ((effective_usage & VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT) != 0u) &&
                ((feats & (VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT |
                           VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT)) == 0u);
            if (sampled_bad || storage_bad || color_bad || ds_bad || input_bad) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
        }

        VkImageViewUsageCreateInfo view_usage_ci{};
        view_usage_ci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO;
        view_usage_ci.usage = static_cast<VkImageUsageFlags>(view_usage);

        VkImageViewCreateInfo ci{};
        ci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        ci.pNext = (view_usage != 0u) ? &view_usage_ci : nullptr;
        ci.flags = static_cast<VkImageViewCreateFlags>(flags);
        ci.image = img->handle;
        ci.viewType = static_cast<VkImageViewType>(view_type);
        ci.format = static_cast<VkFormat>(host_view_format);
        ci.components = {
            static_cast<VkComponentSwizzle>(swiz_r),
            static_cast<VkComponentSwizzle>(swiz_g),
            static_cast<VkComponentSwizzle>(swiz_b),
            static_cast<VkComponentSwizzle>(swiz_a),
        };
        ci.subresourceRange = {
            static_cast<VkImageAspectFlags>(aspect_mask),
            base_mip,
            level_count,
            base_layer,
            layer_count,
        };

        VkImageView view = VK_NULL_HANDLE;
        VkResult res = svc.vk->vkCreateImageView(svc.device, &ci, nullptr, &view);
        if ((res != VK_SUCCESS || view == VK_NULL_HANDLE) && img->is_swapchain_image &&
            ci.format != static_cast<VkFormat>(img->host_format)) {
            ci.format = static_cast<VkFormat>(img->host_format);
            host_view_format = img->host_format;
            view = VK_NULL_HANDLE;
            res = svc.vk->vkCreateImageView(svc.device, &ci, nullptr, &view);
        }
        if (res != VK_SUCCESS || view == VK_NULL_HANDLE) {
            return make_reply((res != VK_SUCCESS) ? res : VK_ERROR_OUT_OF_DEVICE_MEMORY, serial);
        }

        const auto mip_shift = std::min(base_mip, 31u);
        const bool id_swiz =
            (swiz_r == static_cast<uint32_t>(VK_COMPONENT_SWIZZLE_IDENTITY) ||
             swiz_r == static_cast<uint32_t>(VK_COMPONENT_SWIZZLE_R)) &&
            (swiz_g == static_cast<uint32_t>(VK_COMPONENT_SWIZZLE_IDENTITY) ||
             swiz_g == static_cast<uint32_t>(VK_COMPONENT_SWIZZLE_G)) &&
            (swiz_b == static_cast<uint32_t>(VK_COMPONENT_SWIZZLE_IDENTITY) ||
             swiz_b == static_cast<uint32_t>(VK_COMPONENT_SWIZZLE_B)) &&
            (swiz_a == static_cast<uint32_t>(VK_COMPONENT_SWIZZLE_IDENTITY) ||
             swiz_a == static_cast<uint32_t>(VK_COMPONENT_SWIZZLE_A));
        const uint64_t id = table.add_image_view(allocation, VulkanResourceTable::ImageViewEntry{
            .handle = view,
            .image_id = image_id,
            .extent = {std::max(img->width >> mip_shift, 1u), std::max(img->height >> mip_shift, 1u)},
            .format = host_view_format,
            .view_type = view_type,
            .aspect_mask = aspect_mask,
            .base_mip = base_mip,
            .level_count = eff_levels,
            .base_layer = base_layer,
            .layer_count = eff_layers,
            .usage = effective_usage,
            .identity_swizzle = id_swiz,
        });
        ++img->view_ref_count;
        VkWireWriter rw;
        (void)rw.write_pod(id);
        return rw.finish_reply(VK_SUCCESS, serial);
    }

    std::vector<uint8_t> handle_create_sampler(VkWireReader& reader, uint64_t serial) {
        uint32_t flags = 0u;
        uint32_t mag_filter = 0u;
        uint32_t min_filter = 0u;
        uint32_t mipmap_mode = 0u;
        uint32_t addr_u = 0u;
        uint32_t addr_v = 0u;
        uint32_t addr_w = 0u;
        float mip_lod_bias = 0.0f;
        uint32_t aniso_enable = 0u;
        float max_aniso = 1.0f;
        uint32_t compare_enable = 0u;
        uint32_t compare_op = 0u;
        float min_lod = 0.0f;
        float max_lod = 0.0f;
        uint32_t border_color = 0u;
        uint32_t unnormalized = 0u;
        if (!reader.read_pod(flags) || !reader.read_pod(mag_filter) || !reader.read_pod(min_filter) ||
            !reader.read_pod(mipmap_mode) || !reader.read_pod(addr_u) || !reader.read_pod(addr_v) ||
            !reader.read_pod(addr_w) || !reader.read_pod(mip_lod_bias) ||
            !reader.read_pod(aniso_enable) || !reader.read_pod(max_aniso) ||
            !reader.read_pod(compare_enable) || !reader.read_pod(compare_op) ||
            !reader.read_pod(min_lod) || !reader.read_pod(max_lod) ||
            !reader.read_pod(border_color) || !reader.read_pod(unnormalized) || !reader.at_end()) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }
        const auto& svc = table.services();
        const uint32_t max_addr_mode =
            ((svc.host_caps.vk12_feature_bits & kVk12FeatSamplerMirrorClampToEdge) != 0ULL)
                ? static_cast<uint32_t>(VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE)
                : static_cast<uint32_t>(VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER);
        if (flags != 0u ||
            mag_filter > static_cast<uint32_t>(VK_FILTER_LINEAR) ||
            min_filter > static_cast<uint32_t>(VK_FILTER_LINEAR) ||
            mipmap_mode > static_cast<uint32_t>(VK_SAMPLER_MIPMAP_MODE_LINEAR) ||
            addr_u > max_addr_mode || addr_v > max_addr_mode || addr_w > max_addr_mode ||
            compare_op > static_cast<uint32_t>(VK_COMPARE_OP_ALWAYS) ||
            border_color > static_cast<uint32_t>(VK_BORDER_COLOR_INT_OPAQUE_WHITE) ||
            !std::isfinite(mip_lod_bias) || !std::isfinite(min_lod) ||
            !std::isfinite(max_lod) || !std::isfinite(max_aniso) ||
            max_lod < min_lod ||
            (svc.has_device_limits && std::abs(mip_lod_bias) > svc.device_limits.maxSamplerLodBias)) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }
        if (aniso_enable != 0u) {
            if (max_aniso < 1.0f ||
                (svc.has_device_limits && max_aniso > svc.device_limits.maxSamplerAnisotropy)) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
            if (svc.physical_device != VK_NULL_HANDLE &&
                (svc.host_caps.feature_bits & kVkFeatSamplerAnisotropy) == 0ULL) {
                return make_reply(VK_ERROR_FEATURE_NOT_PRESENT, serial);
            }
        }
        if (unnormalized != 0u) {
            const auto is_unnorm_addr = [](uint32_t m) noexcept {
                return m == static_cast<uint32_t>(VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE) ||
                       m == static_cast<uint32_t>(VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER);
            };
            if (mag_filter != min_filter ||
                mipmap_mode != static_cast<uint32_t>(VK_SAMPLER_MIPMAP_MODE_NEAREST) ||
                min_lod != 0.0f || max_lod != 0.0f ||
                !is_unnorm_addr(addr_u) || !is_unnorm_addr(addr_v) ||
                aniso_enable != 0u || compare_enable != 0u) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
        }
        if (!table.can_allocate_sampler()) {
            return make_reply(VK_ERROR_OUT_OF_DEVICE_MEMORY, serial);
        }
        VulkanHandleReservation allocation(table.live_counters(), 1u);
        if (!allocation) {
            return make_reply(VK_ERROR_OUT_OF_DEVICE_MEMORY, serial);
        }
        VkSamplerCreateInfo ci{};
        ci.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        ci.flags = static_cast<VkSamplerCreateFlags>(flags);
        ci.magFilter = static_cast<VkFilter>(mag_filter);
        ci.minFilter = static_cast<VkFilter>(min_filter);
        ci.mipmapMode = static_cast<VkSamplerMipmapMode>(mipmap_mode);
        ci.addressModeU = static_cast<VkSamplerAddressMode>(addr_u);
        ci.addressModeV = static_cast<VkSamplerAddressMode>(addr_v);
        ci.addressModeW = static_cast<VkSamplerAddressMode>(addr_w);
        ci.mipLodBias = mip_lod_bias;
        ci.anisotropyEnable = (aniso_enable != 0u) ? VK_TRUE : VK_FALSE;
        ci.maxAnisotropy = max_aniso;
        ci.compareEnable = (compare_enable != 0u) ? VK_TRUE : VK_FALSE;
        ci.compareOp = static_cast<VkCompareOp>(compare_op);
        ci.minLod = min_lod;
        ci.maxLod = max_lod;
        ci.borderColor = static_cast<VkBorderColor>(border_color);
        ci.unnormalizedCoordinates = (unnormalized != 0u) ? VK_TRUE : VK_FALSE;

        VkSampler sampler = VK_NULL_HANDLE;
        const VkResult res = svc.vk->vkCreateSampler(svc.device, &ci, nullptr, &sampler);
        if (res != VK_SUCCESS || sampler == VK_NULL_HANDLE) {
            return make_reply((res != VK_SUCCESS) ? res : VK_ERROR_OUT_OF_DEVICE_MEMORY, serial);
        }
        const uint64_t id = table.add_sampler(allocation, VulkanResourceTable::SamplerEntry{
            .handle = sampler,
            .unnormalized_coordinates = (unnormalized != 0u),
        });
        VkWireWriter rw;
        (void)rw.write_pod(id);
        return rw.finish_reply(VK_SUCCESS, serial);
    }

    std::vector<uint8_t> handle_allocate_memory(VkWireReader& reader, uint64_t serial) {
        uint64_t allocation_size = 0ULL;
        uint32_t guest_mem_type = 0u;
        uint32_t dedicated_type = 0u;
        uint64_t dedicated_handle = 0ULL;
        uint32_t alloc_flags = 0u;
        if (!reader.read_pod(allocation_size) || !reader.read_pod(guest_mem_type) ||
            !reader.read_pod(dedicated_type) || !reader.read_pod(dedicated_handle)) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }
        if (reader.remaining() == sizeof(uint32_t)) {
            if (!reader.read_pod(alloc_flags)) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
        }
        if (!reader.at_end()) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }
        const uint32_t allowed_alloc_flags =
            table.services().bda_enabled ? static_cast<uint32_t>(VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT) : 0u;
        if ((alloc_flags & ~allowed_alloc_flags) != 0u) {
            return make_reply(VK_ERROR_FEATURE_NOT_PRESENT, serial);
        }
        if (allocation_size == 0ULL || guest_mem_type > 1u || dedicated_type > 2u) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }
        const bool host_visible = (guest_mem_type == 1u);
        if (!table.can_allocate_memory(allocation_size, host_visible)) {
            return make_reply(VK_ERROR_OUT_OF_DEVICE_MEMORY, serial);
        }
        VulkanHandleReservation allocation(table.live_counters(), 1u);
        if (!allocation) {
            return make_reply(VK_ERROR_OUT_OF_DEVICE_MEMORY, serial);
        }

        uint32_t allowed_host_bits = 0u;
        VkMemoryDedicatedAllocateInfo ded_ai{};
        ded_ai.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
        bool has_dedicated = false;
        if (dedicated_type == 1u) {
            const auto* buf = table.find_buffer(dedicated_handle);
            if (buf == nullptr || buf->handle == VK_NULL_HANDLE) {
                return make_reply(VK_ERROR_UNKNOWN, serial);
            }
            if (buf->pending_destroy || buf->bound_memory_id != 0ULL ||
                allocation_size < buf->mem_req_size) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
            ded_ai.buffer = buf->handle;
            allowed_host_bits = buf->host_memory_type_bits;
            has_dedicated = true;
        } else if (dedicated_type == 2u) {
            const auto* img = table.find_image(dedicated_handle);
            if (img == nullptr || img->handle == VK_NULL_HANDLE) {
                return make_reply(VK_ERROR_UNKNOWN, serial);
            }
            if (img->pending_destroy || img->is_swapchain_image ||
                img->bound_memory_id != 0ULL || allocation_size < img->mem_req_size) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
            ded_ai.image = img->handle;
            allowed_host_bits = img->host_memory_type_bits;
            has_dedicated = true;
        }

        const auto& svc = table.services();
        uint32_t host_mem_type = UINT32_MAX;
        if (!resolve_host_memory_type(svc, guest_mem_type, allowed_host_bits, host_mem_type)) {
            return make_reply(VK_ERROR_OUT_OF_DEVICE_MEMORY, serial);
        }

        if (!table.try_reserve_global_memory(allocation_size, host_visible)) {
            return make_reply(VK_ERROR_OUT_OF_DEVICE_MEMORY, serial);
        }
        struct GlobalMemReservationGuard {
            VulkanResourceTable* tbl = nullptr;
            uint64_t bytes = 0ULL;
            bool mapped = false;
            ~GlobalMemReservationGuard() noexcept {
                if (tbl != nullptr) {
                    tbl->release_global_memory(bytes, mapped);
                }
            }
            void release() noexcept { tbl = nullptr; }
        } global_mem_guard{&table, allocation_size, host_visible};

        VkMemoryAllocateFlagsInfo flags_ai{};
        flags_ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO;
        flags_ai.flags = static_cast<VkMemoryAllocateFlags>(alloc_flags);

        VkMemoryAllocateInfo ai{};
        ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        ai.pNext = nullptr;
        if (has_dedicated) {
            ded_ai.pNext = nullptr;
            ai.pNext = &ded_ai;
        }
        if (alloc_flags != 0u) {
            flags_ai.pNext = const_cast<void*>(ai.pNext);
            ai.pNext = &flags_ai;
        }
        ai.allocationSize = allocation_size;
        ai.memoryTypeIndex = host_mem_type;

        VkDeviceMemory mem = VK_NULL_HANDLE;
        const VkResult res = svc.vk->vkAllocateMemory(svc.device, &ai, nullptr, &mem);
        if (res != VK_SUCCESS || mem == VK_NULL_HANDLE) {
            return make_reply((res != VK_SUCCESS) ? res : VK_ERROR_OUT_OF_DEVICE_MEMORY, serial);
        }

        const bool host_coherent =
            (host_mem_type < svc.memory_properties.memoryTypeCount) &&
            ((svc.memory_properties.memoryTypes[host_mem_type].propertyFlags &
              VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0u);

        void* mapped_ptr = nullptr;
        if (host_visible) {
            const VkResult map_res =
                svc.vk->vkMapMemory(svc.device, mem, 0u, VK_WHOLE_SIZE, 0u, &mapped_ptr);
            if (map_res != VK_SUCCESS || mapped_ptr == nullptr) {
                svc.vk->vkFreeMemory(svc.device, mem, nullptr);
                return make_reply((map_res != VK_SUCCESS) ? map_res : VK_ERROR_MEMORY_MAP_FAILED, serial);
            }
            // The guest reads this mapping directly. Nothing from an earlier owner may remain in it.
            std::memset(mapped_ptr, 0, static_cast<size_t>(ai.allocationSize));
            if (!host_coherent && svc.vk->vkFlushMappedMemoryRanges != nullptr) {
                VkMappedMemoryRange range{};
                range.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
                range.memory = mem;
                range.offset = 0u;
                range.size = VK_WHOLE_SIZE;
                (void)svc.vk->vkFlushMappedMemoryRanges(svc.device, 1u, &range);
            }
        }
        const uint64_t id = table.add_memory(allocation, VulkanResourceTable::MemoryEntry{
            .handle = mem,
            .allocation_size = allocation_size,
            .guest_memory_type_index = guest_mem_type,
            .host_memory_type_index = host_mem_type,
            .host_visible = host_visible,
            .host_coherent = host_coherent,
            .device_address_enabled = (alloc_flags & VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT) != 0u,
            .mapped_ptr = mapped_ptr,
            .bind_count = 0u,
            .pending_free = false,
            .dedicated_buffer_id = (dedicated_type == 1u) ? dedicated_handle : 0ULL,
            .dedicated_image_id = (dedicated_type == 2u) ? dedicated_handle : 0ULL,
        });
        global_mem_guard.release();
        VkWireWriter rw;
        (void)rw.write_pod(id);
        return rw.finish_reply(VK_SUCCESS, serial);
    }

    VkResult handle_free_memory(VkWireReader& reader) {
        uint64_t mem_id = 0ULL;
        if (!reader.read_pod(mem_id) || !reader.at_end()) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        if (mem_id == 0ULL) {
            return VK_SUCCESS;
        }
        auto* mem = table.find_memory(mem_id);
        if (mem == nullptr) {
            return VK_ERROR_UNKNOWN;
        }
        if (mem->pending_free) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        if (mem->bind_count > 0u) {
            mem->pending_free = true;
            return VK_SUCCESS;
        }
        table.finalize_free_memory(mem_id);
        return VK_SUCCESS;
    }

    template <typename BindInfoT, typename LookupResFn, typename MakeBindInfoFn, typename BatchBindFn, typename SingleBindFn>
    VkResult handle_bind_memory_common(
        VkWireReader& reader,
        bool is_v2,
        LookupResFn&& lookup_resource,
        MakeBindInfoFn&& make_bind_info,
        BatchBindFn&& batch_bind,
        SingleBindFn&& single_bind) {
        std::vector<vk_wire::WireBindMemoryEntry> entries;
        if (is_v2) {
            if (!reader.read_array(entries, kMaxWireArrayCount) || !reader.at_end() || entries.empty()) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
        } else {
            vk_wire::WireBindMemoryEntry single{};
            if (!reader.read_pod(single.resource_id) || !reader.read_pod(single.memory_id) ||
                !reader.read_pod(single.memory_offset) || !reader.at_end()) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            entries.push_back(single);
        }

        const auto& svc = table.services();
        struct MemoryBindReq {
            VulkanResourceTable::MemoryEntry* mem = nullptr;
            uint32_t required_bits = 0u;
        };
        struct ValidatedEntry {
            VulkanResourceTable::MemoryEntry* mem = nullptr;
            uint64_t memory_id = 0ULL;
            uint64_t memory_offset = 0ULL;
            decltype(lookup_resource(uint64_t{0ULL})) res{};
        };

        std::vector<ValidatedEntry> validated;
        validated.reserve(entries.size());
        std::unordered_map<uint64_t, MemoryBindReq> reqs_by_mem;
        reqs_by_mem.reserve(entries.size());
        std::unordered_set<uint64_t> seen_resources;
        seen_resources.reserve(entries.size());

        // Pre-pass 1: validate every entry (usability, single-bind, alignment, size) and
        // intersect host_memory_type_bits per distinct memory_id.
        for (const auto& e : entries) {
            auto res_entry = lookup_resource(e.resource_id);
            auto* mem = table.find_memory(e.memory_id);
            if (!res_entry || mem == nullptr || mem->handle == VK_NULL_HANDLE) {
                return VK_ERROR_UNKNOWN;
            }
            constexpr bool is_image_bind = std::is_same_v<BindInfoT, VkBindImageMemoryInfo>;
            if (res_entry->pending_destroy || mem->pending_free ||
                res_entry->bound_memory_id != 0ULL ||
                !seen_resources.insert(e.resource_id).second) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            if (mem->dedicated_buffer_id != 0ULL &&
                (is_image_bind || e.resource_id != mem->dedicated_buffer_id || e.memory_offset != 0ULL)) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            if (mem->dedicated_image_id != 0ULL &&
                (!is_image_bind || e.resource_id != mem->dedicated_image_id || e.memory_offset != 0ULL)) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            const uint64_t align = std::max<uint64_t>(res_entry->mem_req_alignment, 1ULL);
            const uint64_t req_size = res_entry->mem_req_size;
            if ((e.memory_offset % align) != 0ULL ||
                e.memory_offset > mem->allocation_size ||
                req_size > mem->allocation_size - e.memory_offset ||
                (req_size == 0ULL && e.memory_offset >= mem->allocation_size)) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            const uint32_t res_bits = res_entry->host_memory_type_bits;
            if (res_bits != 0u) {
                auto [it, inserted] =
                    reqs_by_mem.emplace(e.memory_id, MemoryBindReq{mem, res_bits});
                if (!inserted) {
                    it->second.required_bits &= res_bits;
                    if (it->second.required_bits == 0u) {
                        return VK_ERROR_INITIALIZATION_FAILED;
                    }
                }
            }
            validated.push_back(ValidatedEntry{mem, e.memory_id, e.memory_offset, res_entry});
        }

        // Pre-pass 2: verify every distinct memory_id can satisfy the intersected mask before any realloc.
        for (const auto& [mem_id, req] : reqs_by_mem) {
            (void)mem_id;
            const bool already_compatible =
                (req.mem->host_memory_type_index < 32u) &&
                ((req.required_bits & (1u << req.mem->host_memory_type_index)) != 0u);
            if (already_compatible) {
                continue;
            }
            if (req.mem->bind_count != 0u || req.mem->host_visible ||
                req.mem->dedicated_buffer_id != 0ULL || req.mem->dedicated_image_id != 0ULL) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            uint32_t candidate_type = UINT32_MAX;
            if (!resolve_host_memory_type(
                    svc, req.mem->guest_memory_type_index, req.required_bits, candidate_type)) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
        }

        // Pre-pass 3: reallocate each incompatible unbound MemoryEntry at most once.
        for (auto& [mem_id, req] : reqs_by_mem) {
            (void)mem_id;
            const VkResult result = ensure_memory_compatible_for_bind(*req.mem, req.required_bits);
            if (result != VK_SUCCESS) {
                return result;
            }
        }

        std::vector<BindInfoT> bind_infos;
        std::vector<VulkanResourceTable::MemoryEntry*> mem_ptrs;
        bind_infos.reserve(validated.size());
        mem_ptrs.reserve(validated.size());
        for (const auto& v : validated) {
            bind_infos.push_back(make_bind_info(v.res, v.mem->handle, v.memory_offset));
            mem_ptrs.push_back(v.mem);
        }

        if (is_v2 && batch_bind != nullptr) {
            const VkResult res = batch_bind(
                svc.device, static_cast<uint32_t>(bind_infos.size()), bind_infos.data());
            if (res == VK_SUCCESS) {
                for (size_t k = 0u; k < validated.size(); ++k) {
                    ++mem_ptrs[k]->bind_count;
                    if constexpr (requires { validated[k].res->bound_memory_id; }) {
                        validated[k].res->bound_memory_id = validated[k].memory_id;
                        validated[k].res->bound_memory_offset = validated[k].memory_offset;
                    }
                }
            }
            return res;
        }
        for (size_t k = 0u; k < bind_infos.size(); ++k) {
            const VkResult res = single_bind(bind_infos[k]);
            if (res != VK_SUCCESS) {
                return res;
            }
            ++mem_ptrs[k]->bind_count;
            if constexpr (requires { validated[k].res->bound_memory_id; }) {
                validated[k].res->bound_memory_id = validated[k].memory_id;
                validated[k].res->bound_memory_offset = validated[k].memory_offset;
            }
        }
        return VK_SUCCESS;
    }

    VkResult handle_bind_buffer_memory(VkWireReader& reader, bool is_v2) {
        const auto& svc = table.services();
        auto bind2 = (svc.vk->vkBindBufferMemory2 != nullptr)
                         ? svc.vk->vkBindBufferMemory2
                         : svc.vk->vkBindBufferMemory2KHR;
        return handle_bind_memory_common<VkBindBufferMemoryInfo>(
            reader,
            is_v2,
            [this](uint64_t id) -> VulkanResourceTable::BufferEntry* {
                auto* buf = table.find_buffer(id);
                return (buf != nullptr && buf->handle != VK_NULL_HANDLE) ? buf : nullptr;
            },
            [](VulkanResourceTable::BufferEntry* buf, VkDeviceMemory mem, uint64_t off) {
                VkBindBufferMemoryInfo info{};
                info.sType = VK_STRUCTURE_TYPE_BIND_BUFFER_MEMORY_INFO;
                info.buffer = buf->handle;
                info.memory = mem;
                info.memoryOffset = off;
                return info;
            },
            bind2,
            [&svc](const VkBindBufferMemoryInfo& info) {
                return svc.vk->vkBindBufferMemory(svc.device, info.buffer, info.memory, info.memoryOffset);
            });
    }

    VkResult handle_bind_image_memory(VkWireReader& reader, bool is_v2) {
        bool hit_swapchain = false;
        const auto& svc = table.services();
        auto bind2 = (svc.vk->vkBindImageMemory2 != nullptr)
                         ? svc.vk->vkBindImageMemory2
                         : svc.vk->vkBindImageMemory2KHR;
        const VkResult res = handle_bind_memory_common<VkBindImageMemoryInfo>(
            reader,
            is_v2,
            [this, &hit_swapchain](uint64_t id) -> VulkanResourceTable::ImageEntry* {
                auto* img = table.find_image(id);
                if (img == nullptr || img->handle == VK_NULL_HANDLE) {
                    return nullptr;
                }
                if (img->is_swapchain_image) {
                    hit_swapchain = true;
                    return nullptr;
                }
                return img;
            },
            [](VulkanResourceTable::ImageEntry* img, VkDeviceMemory mem, uint64_t off) {
                VkBindImageMemoryInfo info{};
                info.sType = VK_STRUCTURE_TYPE_BIND_IMAGE_MEMORY_INFO;
                info.image = img->handle;
                info.memory = mem;
                info.memoryOffset = off;
                return info;
            },
            bind2,
            [&svc](const VkBindImageMemoryInfo& info) {
                return svc.vk->vkBindImageMemory(svc.device, info.image, info.memory, info.memoryOffset);
            });
        return hit_swapchain ? VK_ERROR_INITIALIZATION_FAILED : res;
    }

    VkResult handle_memory_upload(VkWireReader& reader, std::unique_lock<std::mutex>& table_lock) {
        uint64_t mem_id = 0ULL;
        uint64_t offset = 0ULL;
        std::span<const uint8_t> data;
        if (!reader.read_pod(mem_id) || !reader.read_pod(offset) ||
            !reader.read_bytes(data, kMaxVkPacketBytes) || !reader.at_end()) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        auto* mem = table.find_memory(mem_id);
        if (mem == nullptr || mem->handle == VK_NULL_HANDLE) {
            return VK_ERROR_UNKNOWN;
        }
        if (mem->pending_free || !mem->host_visible || mem->mapped_ptr == nullptr) {
            table.mark_protocol_violation();
            return VK_ERROR_MEMORY_MAP_FAILED;
        }
        const uint64_t size = static_cast<uint64_t>(data.size());
        if (offset > mem->allocation_size || size > mem->allocation_size - offset) {
            table.mark_protocol_violation();
            return VK_ERROR_MEMORY_MAP_FAILED;
        }
        if (mem->indirect_use_serial > table.completed_serial()) {
            const VkResult wr = table.wait_for_serial_unlocked(table_lock, mem->indirect_use_serial);
            if (wr != VK_SUCCESS) {
                return wr;
            }
            mem = table.find_memory(mem_id);
            if (mem == nullptr || mem->handle == VK_NULL_HANDLE) {
                return VK_ERROR_UNKNOWN;
            }
            if (mem->pending_free || !mem->host_visible || mem->mapped_ptr == nullptr ||
                offset > mem->allocation_size || size > mem->allocation_size - offset) {
                table.mark_protocol_violation();
                return VK_ERROR_MEMORY_MAP_FAILED;
            }
        }
        if (size > 0ULL) {
            std::memcpy(static_cast<uint8_t*>(mem->mapped_ptr) + offset, data.data(), data.size());
            const auto& svc = table.services();
            if (!mem->host_coherent && svc.vk->vkFlushMappedMemoryRanges != nullptr) {
                const VkMappedMemoryRange range = make_aligned_memory_range(
                    mem->handle, offset, size, mem->allocation_size, svc.non_coherent_atom_size);
                return svc.vk->vkFlushMappedMemoryRanges(svc.device, 1u, &range);
            }
        }
        return VK_SUCCESS;
    }

    std::vector<uint8_t> handle_memory_download(VkWireReader& reader, uint64_t serial) {
        uint64_t mem_id = 0ULL;
        uint64_t offset = 0ULL;
        uint64_t size = 0ULL;
        if (!reader.read_pod(mem_id) || !reader.read_pod(offset) ||
            !reader.read_pod(size) || !reader.at_end()) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }
        auto* mem = table.find_memory(mem_id);
        if (mem == nullptr || mem->handle == VK_NULL_HANDLE) {
            return make_reply(VK_ERROR_UNKNOWN, serial);
        }
        if (mem->pending_free || !mem->host_visible || mem->mapped_ptr == nullptr) {
            table.mark_protocol_violation();
            return make_reply(VK_ERROR_MEMORY_MAP_FAILED, serial);
        }
        if (size > static_cast<uint64_t>(kMaxVkReplyPayloadBytes - sizeof(uint32_t)) ||
            offset > mem->allocation_size || size > mem->allocation_size - offset) {
            table.mark_protocol_violation();
            return make_reply(VK_ERROR_MEMORY_MAP_FAILED, serial);
        }
        const auto& svc = table.services();
        if (size > 0ULL && !mem->host_coherent && svc.vk->vkInvalidateMappedMemoryRanges != nullptr) {
            const VkMappedMemoryRange range = make_aligned_memory_range(
                mem->handle, offset, size, mem->allocation_size, svc.non_coherent_atom_size);
            const VkResult inv_res = svc.vk->vkInvalidateMappedMemoryRanges(svc.device, 1u, &range);
            if (inv_res != VK_SUCCESS) {
                return make_reply(inv_res, serial);
            }
        }
        VkWireWriter rw;
        if (!rw.write_bytes(
                static_cast<const uint8_t*>(mem->mapped_ptr) + offset,
                static_cast<size_t>(size))) {
            return make_reply(VK_ERROR_OUT_OF_HOST_MEMORY, serial);
        }
        return rw.finish_reply(VK_SUCCESS, serial);
    }

    std::vector<uint8_t> handle_create_shader_module(VkWireReader& reader, uint64_t serial) {
        uint32_t flags = 0u;
        std::span<const uint8_t> code;
        if (!reader.read_pod(flags) || !reader.read_bytes(code, kMaxShaderCodeBytes) || !reader.at_end()) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }
        if (flags != 0u || code.size() < 20u || (code.size() % sizeof(uint32_t)) != 0u) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }
        std::vector<uint32_t> words(code.size() / sizeof(uint32_t));
        std::memcpy(words.data(), code.data(), code.size());
        const auto& svc = table.services();
        SpirvValidationResult spv_res =
            validate_guest_spirv(words, svc.host_caps.api_version, svc.bda_enabled);
        if (!spv_res.valid || spv_res.static_use.has_unsupported_execution_model) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }
        auto is_spirv_cap_allowed = [&](uint32_t cap) noexcept -> bool {
            const uint64_t f = svc.host_caps.feature_bits;
            const uint64_t f11 = svc.host_caps.vk11_feature_bits;
            const uint64_t f12 = svc.host_caps.vk12_feature_bits;
            const uint64_t f13 = svc.host_caps.vk13_feature_bits;
            const uint32_t api = svc.host_caps.api_version;
            const uint32_t sg = svc.subgroup_supported_operations;
            switch (cap) {
                case 0u:  // SpvCapabilityMatrix
                case 1u:  // SpvCapabilityShader
                case 40u: // SpvCapabilityInputAttachment
                case 43u: // SpvCapabilitySampled1D
                case 44u: // SpvCapabilityImage1D
                case 46u: // SpvCapabilitySampledBuffer
                case 47u: // SpvCapabilityImageBuffer
                case 50u: // SpvCapabilityImageQuery
                case 51u: // SpvCapabilityDerivativeControl
                    return true;
                case 4437u: // SpvCapabilityDeviceGroup
                    return api >= kVkApiVersion1_1;
                case 2u: // SpvCapabilityGeometry
                    return (f & kVkFeatGeometryShader) != 0ULL;
                case 3u: // SpvCapabilityTessellation
                    return (f & kVkFeatTessellationShader) != 0ULL;
                case 9u: // SpvCapabilityFloat16
                    return (f12 & kVk12FeatShaderFloat16) != 0ULL;
                case 10u: // SpvCapabilityFloat64
                    return (f & kVkFeatShaderFloat64) != 0ULL;
                case 11u: // SpvCapabilityInt64
                    return (f & kVkFeatShaderInt64) != 0ULL;
                case 22u: // SpvCapabilityInt16
                    return (f & kVkFeatShaderInt16) != 0ULL;
                case 23u: // SpvCapabilityTessellationPointSize
                case 24u: // SpvCapabilityGeometryPointSize
                    return (f & kVkFeatShaderTessellationAndGeometryPointSize) != 0ULL;
                case 25u: // SpvCapabilityImageGatherExtended
                    return (f & kVkFeatShaderImageGatherExtended) != 0ULL;
                case 27u: // SpvCapabilityStorageImageMultisample
                case 48u: // SpvCapabilityImageMSArray
                    return (f & kVkFeatShaderStorageImageMultisample) != 0ULL;
                case 28u: // SpvCapabilityUniformBufferArrayDynamicIndexing
                    return (f & kVkFeatShaderUniformBufferArrayDynamicIndexing) != 0ULL;
                case 29u: // SpvCapabilitySampledImageArrayDynamicIndexing
                    return (f & kVkFeatShaderSampledImageArrayDynamicIndexing) != 0ULL;
                case 30u: // SpvCapabilityStorageBufferArrayDynamicIndexing
                    return (f & kVkFeatShaderStorageBufferArrayDynamicIndexing) != 0ULL;
                case 31u: // SpvCapabilityStorageImageArrayDynamicIndexing
                    return (f & kVkFeatShaderStorageImageArrayDynamicIndexing) != 0ULL;
                case 32u: // SpvCapabilityClipDistance
                    return (f & kVkFeatShaderClipDistance) != 0ULL;
                case 33u: // SpvCapabilityCullDistance
                    return (f & kVkFeatShaderCullDistance) != 0ULL;
                case 34u: // SpvCapabilityImageCubeArray
                    return (f & kVkFeatImageCubeArray) != 0ULL;
                case 35u: // SpvCapabilitySampleRateShading
                case 52u: // SpvCapabilityInterpolationFunction
                    return (f & kVkFeatSampleRateShading) != 0ULL;
                case 39u: // SpvCapabilityInt8
                    return (f12 & kVk12FeatShaderInt8) != 0ULL;
                case 49u: // SpvCapabilityStorageImageExtendedFormats
                    return (f & kVkFeatShaderStorageImageExtendedFormats) != 0ULL;
                case 55u: // SpvCapabilityStorageImageReadWithoutFormat
                    return (f & kVkFeatShaderStorageImageReadWithoutFormat) != 0ULL;
                case 56u: // SpvCapabilityStorageImageWriteWithoutFormat
                    return (f & kVkFeatShaderStorageImageWriteWithoutFormat) != 0ULL;
                case 57u: // SpvCapabilityMultiViewport
                    return (f & kVkFeatMultiViewport) != 0ULL;
                case 61u: // SpvCapabilityGroupNonUniform
                    return api >= kVkApiVersion1_1 && (sg & VK_SUBGROUP_FEATURE_BASIC_BIT) != 0u;
                case 62u: // SpvCapabilityGroupNonUniformVote
                    return api >= kVkApiVersion1_1 && (sg & VK_SUBGROUP_FEATURE_VOTE_BIT) != 0u;
                case 63u: // SpvCapabilityGroupNonUniformArithmetic
                    return api >= kVkApiVersion1_1 && (sg & VK_SUBGROUP_FEATURE_ARITHMETIC_BIT) != 0u;
                case 64u: // SpvCapabilityGroupNonUniformBallot
                    return api >= kVkApiVersion1_1 && (sg & VK_SUBGROUP_FEATURE_BALLOT_BIT) != 0u;
                case 65u: // SpvCapabilityGroupNonUniformShuffle
                    return api >= kVkApiVersion1_1 && (sg & VK_SUBGROUP_FEATURE_SHUFFLE_BIT) != 0u;
                case 66u: // SpvCapabilityGroupNonUniformShuffleRelative
                    return api >= kVkApiVersion1_1 && (sg & VK_SUBGROUP_FEATURE_SHUFFLE_RELATIVE_BIT) != 0u;
                case 67u: // SpvCapabilityGroupNonUniformClustered
                    return api >= kVkApiVersion1_1 && (sg & VK_SUBGROUP_FEATURE_CLUSTERED_BIT) != 0u;
                case 68u: // SpvCapabilityGroupNonUniformQuad
                    return api >= kVkApiVersion1_1 && (sg & VK_SUBGROUP_FEATURE_QUAD_BIT) != 0u;
                case 4427u: // SpvCapabilityDrawParameters
                    return (f11 & kVk11FeatShaderDrawParameters) != 0ULL;
                case 4433u: // SpvCapabilityStorageBuffer16BitAccess
                    return (f11 & kVk11FeatStorageBuffer16BitAccess) != 0ULL;
                case 4434u: // SpvCapabilityStorageUniform16
                    return (f11 & kVk11FeatUniformAndStorageBuffer16) != 0ULL;
                case 4435u: // SpvCapabilityStoragePushConstant16
                    return (f11 & kVk11FeatStoragePushConstant16) != 0ULL;
                case 4436u: // SpvCapabilityStorageInputOutput16
                    return (f11 & kVk11FeatStorageInputOutput16) != 0ULL;
                case 4439u: // SpvCapabilityMultiView
                    return (f11 & kVk11FeatMultiview) != 0ULL;
                case 4448u: // SpvCapabilityStorageBuffer8BitAccess
                    return (f12 & kVk12FeatStorageBuffer8BitAccess) != 0ULL;
                case 4449u: // SpvCapabilityUniformAndStorageBuffer8BitAccess
                    return (f12 & kVk12FeatUniformAndStorageBuffer8Bit) != 0ULL;
                case 4450u: // SpvCapabilityStoragePushConstant8
                    return (f12 & kVk12FeatStoragePushConstant8) != 0ULL;
                case 5301u: // SpvCapabilityShaderNonUniform
                    return (f12 & kVk12FeatDescriptorIndexing) != 0ULL;
                case 5302u: // SpvCapabilityRuntimeDescriptorArray
                    return (f12 & kVk12FeatRuntimeDescriptorArray) != 0ULL;
                case 5345u: // SpvCapabilityVulkanMemoryModel
                    return (f12 & kVk12FeatVulkanMemoryModel) != 0ULL;
                case 5346u: // SpvCapabilityVulkanMemoryModelDeviceScope
                    return (f12 & kVk12FeatVulkanMemoryModelDeviceScope) != 0ULL;
                case 5347u: // SpvCapabilityPhysicalStorageBufferAddresses (per-UID VkDevice isolated)
                    return svc.bda_enabled && (f12 & kVk12FeatBufferDeviceAddress) != 0ULL;
                case 5379u: // SpvCapabilityDemoteToHelperInvocation
                    return (f13 & kVk13FeatShaderDemoteToHelperInvocation) != 0ULL;
                case 6016u: // SpvCapabilityDotProduct
                case 6017u: // SpvCapabilityDotProductInputAll
                case 6018u: // SpvCapabilityDotProductInput4x8Bit
                case 6019u: // SpvCapabilityDotProductInput4x8BitPacked
                    return (f13 & kVk13FeatShaderIntegerDotProduct) != 0ULL;
                default:
                    // Default-deny all other capabilities.
                    return false;
            }
        };
        for (uint32_t cap : spv_res.static_use.capabilities) {
            if (!is_spirv_cap_allowed(cap)) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
        }
        auto is_spirv_ext_allowed = [&](std::string_view ext) noexcept -> bool {
            const uint64_t f11 = svc.host_caps.vk11_feature_bits;
            const uint64_t f12 = svc.host_caps.vk12_feature_bits;
            const uint64_t f13 = svc.host_caps.vk13_feature_bits;
            const uint32_t api = svc.host_caps.api_version;
            if (ext == "SPV_KHR_storage_buffer_storage_class" || ext == "SPV_KHR_device_group") {
                return api >= kVkApiVersion1_1;
            }
            if (ext == "SPV_KHR_16bit_storage") {
                return api >= kVkApiVersion1_1 &&
                       (f11 & (kVk11FeatStorageBuffer16BitAccess | kVk11FeatUniformAndStorageBuffer16 |
                               kVk11FeatStoragePushConstant16 | kVk11FeatStorageInputOutput16)) != 0ULL;
            }
            if (ext == "SPV_KHR_shader_draw_parameters") {
                return api >= kVkApiVersion1_1 && (f11 & kVk11FeatShaderDrawParameters) != 0ULL;
            }
            if (ext == "SPV_KHR_multiview") {
                return api >= kVkApiVersion1_1 && (f11 & kVk11FeatMultiview) != 0ULL;
            }
            if (ext == "SPV_KHR_8bit_storage") {
                return api >= kVkApiVersion1_2 &&
                       (f12 & (kVk12FeatStorageBuffer8BitAccess | kVk12FeatUniformAndStorageBuffer8Bit |
                               kVk12FeatStoragePushConstant8)) != 0ULL;
            }
            if (ext == "SPV_KHR_float_controls") {
                return api >= kVkApiVersion1_2;
            }
            if (ext == "SPV_KHR_vulkan_memory_model") {
                return api >= kVkApiVersion1_2 && (f12 & kVk12FeatVulkanMemoryModel) != 0ULL;
            }
            if (ext == "SPV_EXT_descriptor_indexing") {
                return api >= kVkApiVersion1_2 && (f12 & kVk12FeatDescriptorIndexing) != 0ULL;
            }
            if (ext == "SPV_KHR_physical_storage_buffer") {
                return svc.bda_enabled && api >= kVkApiVersion1_2 &&
                       (f12 & kVk12FeatBufferDeviceAddress) != 0ULL;
            }
            if (ext == "SPV_EXT_demote_to_helper_invocation") {
                return (f13 & kVk13FeatShaderDemoteToHelperInvocation) != 0ULL;
            }
            if (ext == "SPV_KHR_integer_dot_product") {
                return (f13 & kVk13FeatShaderIntegerDotProduct) != 0ULL;
            }
            if (ext == "SPV_KHR_non_semantic_info" ||
                ext == "SPV_KHR_terminate_invocation" ||
                ext == "SPV_KHR_zero_initialize_workgroup_memory" ||
                ext == "SPV_KHR_no_integer_wrap_decoration") {
                return api >= kVkApiVersion1_3;
            }
            return false;
        };
        for (const auto& ext : spv_res.static_use.extensions) {
            if (!is_spirv_ext_allowed(ext)) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
        }
        auto is_spirv_ext_inst_allowed = [&](std::string_view name) noexcept -> bool {
            if (name == "GLSL.std.450") {
                return true;
            }
            if (name == "NonSemantic.Shader.DebugInfo.100" || name == "NonSemantic.DebugPrintf") {
                return svc.host_caps.api_version >= kVkApiVersion1_3;
            }
            return false;
        };
        for (const auto& ext_inst : spv_res.static_use.ext_inst_imports) {
            if (!is_spirv_ext_inst_allowed(ext_inst)) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
        }
        for (const auto& ep : spv_res.static_use.entry_points) {
            if (ep.stage_bit == static_cast<uint32_t>(VK_SHADER_STAGE_GEOMETRY_BIT) &&
                (svc.host_caps.feature_bits & kVkFeatGeometryShader) == 0ULL) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
            if ((ep.stage_bit == static_cast<uint32_t>(VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT) ||
                 ep.stage_bit == static_cast<uint32_t>(VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT)) &&
                (svc.host_caps.feature_bits & kVkFeatTessellationShader) == 0ULL) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
        }
        if (!validate_spirv_interface_limits(spv_res.static_use, svc)) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }
        if (!table.can_allocate_shader_module()) {
            return make_reply(VK_ERROR_OUT_OF_DEVICE_MEMORY, serial);
        }
        VulkanHandleReservation allocation(table.live_counters(), 1u);
        if (!allocation) {
            return make_reply(VK_ERROR_OUT_OF_DEVICE_MEMORY, serial);
        }
        VkShaderModuleCreateInfo ci{};
        ci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        ci.flags = static_cast<VkShaderModuleCreateFlags>(flags);
        ci.codeSize = code.size();
        ci.pCode = words.data();
        VkShaderModule mod = VK_NULL_HANDLE;
        const VkResult res = svc.vk->vkCreateShaderModule(svc.device, &ci, nullptr, &mod);
        if (res != VK_SUCCESS || mod == VK_NULL_HANDLE) {
            return make_reply((res != VK_SUCCESS) ? res : VK_ERROR_OUT_OF_DEVICE_MEMORY, serial);
        }
        const uint64_t id = table.add_shader_module(allocation, VulkanResourceTable::ShaderModuleEntry{
            .handle = mod,
            .static_use = std::move(spv_res.static_use),
        });
        VkWireWriter rw;
        (void)rw.write_pod(id);
        return rw.finish_reply(VK_SUCCESS, serial);
    }

    std::vector<uint8_t> handle_create_descriptor_set_layout(VkWireReader& reader, uint64_t serial) {
        uint32_t flags = 0u;
        uint32_t binding_count = 0u;
        if (!reader.read_pod(flags) || !reader.read_pod(binding_count) ||
            flags != 0u || binding_count > 1024u) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }
        const auto& svc = table.services();
        if (!table.can_allocate_descriptor_set_layout()) {
            return make_reply(VK_ERROR_OUT_OF_DEVICE_MEMORY, serial);
        }
        VulkanHandleReservation allocation(table.live_counters(), 1u);
        if (!allocation) {
            return make_reply(VK_ERROR_OUT_OF_DEVICE_MEMORY, serial);
        }
        std::vector<VkDescriptorSetLayoutBinding> bindings;
        bindings.reserve(binding_count);
        auto layout_def = std::make_shared<VulkanResourceTable::DescriptorSetLayoutDef>();
        layout_def->flags = flags;
        layout_def->bindings.reserve(binding_count);
        std::deque<std::vector<VkSampler>> immutable_samplers_arena;
        uint32_t inline_ub_bindings = 0u;
        for (uint32_t i = 0u; i < binding_count; ++i) {
            uint32_t binding = 0u;
            uint32_t desc_type = 0u;
            uint32_t desc_count = 0u;
            uint32_t stage_flags = 0u;
            uint32_t imm_count = 0u;
            if (!reader.read_pod(binding) || !reader.read_pod(desc_type) ||
                !reader.read_pod(desc_count) || !reader.read_pod(stage_flags) ||
                !reader.read_pod(imm_count) ||
                binding > kMaxDescriptorBindingIndex || imm_count > 256u) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
            if (imm_count > 0u &&
                (imm_count != desc_count ||
                 (desc_type != static_cast<uint32_t>(VK_DESCRIPTOR_TYPE_SAMPLER) &&
                  desc_type != static_cast<uint32_t>(VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER)))) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
            if (descriptor_payload_kind_for_type(desc_type) == UINT32_MAX ||
                !is_valid_shader_stage_mask(stage_flags, desc_count == 0u)) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
            if (desc_type == static_cast<uint32_t>(VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT) &&
                desc_count > 0u &&
                (stage_flags & ~static_cast<uint32_t>(VK_SHADER_STAGE_FRAGMENT_BIT)) != 0u) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
            if (desc_type == static_cast<uint32_t>(VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK)) {
                if (!svc.inline_uniform_block_enabled) {
                    return make_reply(VK_ERROR_FEATURE_NOT_PRESENT, serial);
                }
                const uint32_t max_iub_sz =
                    (svc.host_caps.max_inline_uniform_block_size > 0u)
                        ? std::min<uint32_t>(svc.host_caps.max_inline_uniform_block_size, 65536u)
                        : 65536u;
                ++inline_ub_bindings;
                if ((desc_count % 4u) != 0u || desc_count > max_iub_sz ||
                    (svc.host_caps.max_descriptor_set_inline_uniform_blocks > 0u &&
                     inline_ub_bindings > svc.host_caps.max_descriptor_set_inline_uniform_blocks)) {
                    return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                }
            } else if (desc_count > 4096u) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
            auto [bit, inserted] = layout_def->bindings.emplace(
                binding,
                VulkanResourceTable::DescriptorBindingSpec{
                    .descriptor_type = desc_type,
                    .descriptor_count = desc_count,
                    .stage_flags = stage_flags,
                    .binding_flags = 0u,
                    .immutable_sampler_ids = {},
                });
            if (!inserted) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
            VkDescriptorSetLayoutBinding b{};
            b.binding = binding;
            b.descriptorType = static_cast<VkDescriptorType>(desc_type);
            b.descriptorCount = desc_count;
            b.stageFlags = static_cast<VkShaderStageFlags>(stage_flags);
            if (imm_count > 0u) {
                auto& samps = immutable_samplers_arena.emplace_back();
                samps.reserve(imm_count);
                bit->second.immutable_sampler_ids.reserve(imm_count);
                for (uint32_t s = 0u; s < imm_count; ++s) {
                    uint64_t samp_id = 0ULL;
                    if (!reader.read_pod(samp_id)) {
                        return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                    }
                    const auto* samp = table.find_sampler(samp_id);
                    if (samp == nullptr || samp->handle == VK_NULL_HANDLE) {
                        return make_reply(VK_ERROR_UNKNOWN, serial);
                    }
                    samps.push_back(samp->handle);
                    bit->second.immutable_sampler_ids.push_back(samp_id);
                }
                b.pImmutableSamplers = samps.data();
            }
            bindings.push_back(b);
        }
        if (!reader.at_end()) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }

        VkDescriptorSetLayoutCreateInfo ci{};
        ci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        ci.flags = static_cast<VkDescriptorSetLayoutCreateFlags>(flags);
        ci.bindingCount = static_cast<uint32_t>(bindings.size());
        ci.pBindings = bindings.empty() ? nullptr : bindings.data();
        VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
        const VkResult res = svc.vk->vkCreateDescriptorSetLayout(svc.device, &ci, nullptr, &dsl);
        if (res != VK_SUCCESS || dsl == VK_NULL_HANDLE) {
            return make_reply((res != VK_SUCCESS) ? res : VK_ERROR_OUT_OF_DEVICE_MEMORY, serial);
        }
        const uint64_t id = table.add_descriptor_set_layout(allocation,
            VulkanResourceTable::DescriptorSetLayoutEntry{
                .handle = dsl,
                .def = std::move(layout_def),
            });
        VkWireWriter rw;
        (void)rw.write_pod(id);
        return rw.finish_reply(VK_SUCCESS, serial);
    }

    std::vector<uint8_t> handle_create_pipeline_layout(VkWireReader& reader, uint64_t serial) {
        uint32_t flags = 0u;
        std::vector<uint64_t> set_layout_ids;
        std::vector<vk_wire::WirePushConstantRange> wire_ranges;
        if (!reader.read_pod(flags) || !reader.read_array(set_layout_ids, 64u) ||
            !reader.read_array(wire_ranges, 64u) || !reader.at_end() || flags != 0u) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }
        if (!table.can_allocate_pipeline_layout()) {
            return make_reply(VK_ERROR_OUT_OF_DEVICE_MEMORY, serial);
        }
        VulkanHandleReservation allocation(table.live_counters(), 1u);
        if (!allocation) {
            return make_reply(VK_ERROR_OUT_OF_DEVICE_MEMORY, serial);
        }
        const auto& svc = table.services();
        if (svc.host_caps.max_bound_descriptor_sets != 0u &&
            set_layout_ids.size() > svc.host_caps.max_bound_descriptor_sets) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }
        std::vector<VkDescriptorSetLayout> set_layouts;
        std::vector<std::shared_ptr<const VulkanResourceTable::DescriptorSetLayoutDef>> set_layout_defs;
        set_layouts.reserve(set_layout_ids.size());
        set_layout_defs.reserve(set_layout_ids.size());
        for (uint64_t dsl_id : set_layout_ids) {
            const auto* dsl = table.find_descriptor_set_layout(dsl_id);
            if (dsl == nullptr || dsl->handle == VK_NULL_HANDLE || !dsl->def) {
                return make_reply(VK_ERROR_UNKNOWN, serial);
            }
            if (!table.immutable_samplers_live(dsl->def->bindings)) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
            set_layouts.push_back(dsl->handle);
            set_layout_defs.push_back(dsl->def);
        }
        if (svc.has_device_limits) {
            const auto& lim = svc.device_limits;
            uint64_t tot_samplers = 0ULL;
            uint64_t tot_ub = 0ULL;
            uint64_t tot_ub_dyn = 0ULL;
            uint64_t tot_sb = 0ULL;
            uint64_t tot_sb_dyn = 0ULL;
            uint64_t tot_sampled = 0ULL;
            uint64_t tot_storage_img = 0ULL;
            uint64_t tot_input = 0ULL;
            constexpr std::array<uint32_t, 6> kStages = {
                VK_SHADER_STAGE_VERTEX_BIT,
                VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT,
                VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT,
                VK_SHADER_STAGE_GEOMETRY_BIT,
                VK_SHADER_STAGE_FRAGMENT_BIT,
                VK_SHADER_STAGE_COMPUTE_BIT,
            };
            std::array<uint64_t, 6> st_samplers{}, st_ub{}, st_sb{}, st_sampled{}, st_storage_img{}, st_input{};
            for (const auto& def : set_layout_defs) {
                for (const auto& [binding_idx, spec] : def->bindings) {
                    (void)binding_idx;
                    const uint64_t c = spec.descriptor_count;
                    if (c == 0ULL) {
                        continue;
                    }
                    const uint32_t stages =
                        (spec.stage_flags == static_cast<uint32_t>(VK_SHADER_STAGE_ALL))
                            ? kAllowedCoreShaderStageBits
                            : ((spec.stage_flags == static_cast<uint32_t>(VK_SHADER_STAGE_ALL_GRAPHICS))
                                   ? static_cast<uint32_t>(VK_SHADER_STAGE_ALL_GRAPHICS)
                                   : spec.stage_flags);
                    auto add_stage = [&](std::array<uint64_t, 6>& arr) {
                        for (size_t s = 0u; s < kStages.size(); ++s) {
                            if ((stages & kStages[s]) != 0u) {
                                arr[s] += c;
                            }
                        }
                    };
                    switch (spec.descriptor_type) {
                        case VK_DESCRIPTOR_TYPE_SAMPLER:
                            tot_samplers += c;
                            add_stage(st_samplers);
                            break;
                        case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER:
                            tot_samplers += c;
                            tot_sampled += c;
                            add_stage(st_samplers);
                            add_stage(st_sampled);
                            break;
                        case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
                        case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
                            tot_sampled += c;
                            add_stage(st_sampled);
                            break;
                        case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
                        case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER:
                            tot_storage_img += c;
                            add_stage(st_storage_img);
                            break;
                        case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
                            tot_ub += c;
                            add_stage(st_ub);
                            break;
                        case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC:
                            tot_ub_dyn += c;
                            add_stage(st_ub);
                            break;
                        case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
                            tot_sb += c;
                            add_stage(st_sb);
                            break;
                        case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC:
                            tot_sb_dyn += c;
                            add_stage(st_sb);
                            break;
                        case VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT:
                            tot_input += c;
                            add_stage(st_input);
                            break;
                        default:
                            break;
                    }
                }
            }
            if (tot_samplers > lim.maxDescriptorSetSamplers ||
                tot_ub > lim.maxDescriptorSetUniformBuffers ||
                tot_ub_dyn > lim.maxDescriptorSetUniformBuffersDynamic ||
                tot_sb > lim.maxDescriptorSetStorageBuffers ||
                tot_sb_dyn > lim.maxDescriptorSetStorageBuffersDynamic ||
                tot_sampled > lim.maxDescriptorSetSampledImages ||
                tot_storage_img > lim.maxDescriptorSetStorageImages ||
                tot_input > lim.maxDescriptorSetInputAttachments) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
            for (size_t s = 0u; s < kStages.size(); ++s) {
                const uint64_t total_res =
                    st_samplers[s] + st_ub[s] + st_sb[s] + st_sampled[s] + st_storage_img[s] + st_input[s];
                if (st_samplers[s] > lim.maxPerStageDescriptorSamplers ||
                    st_ub[s] > lim.maxPerStageDescriptorUniformBuffers ||
                    st_sb[s] > lim.maxPerStageDescriptorStorageBuffers ||
                    st_sampled[s] > lim.maxPerStageDescriptorSampledImages ||
                    st_storage_img[s] > lim.maxPerStageDescriptorStorageImages ||
                    st_input[s] > lim.maxPerStageDescriptorInputAttachments ||
                    total_res > lim.maxPerStageResources) {
                    return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                }
            }
        }
        const uint32_t max_pc = svc.host_caps.max_push_constants_size;
        std::vector<VkPushConstantRange> ranges;
        std::vector<VulkanResourceTable::PushRange> tracked_ranges;
        ranges.reserve(wire_ranges.size());
        tracked_ranges.reserve(wire_ranges.size());
        uint32_t seen_stages = 0u;
        for (const auto& wr : wire_ranges) {
            if (!is_valid_shader_stage_mask(wr.stage_flags, false) || wr.size == 0u ||
                (wr.offset % 4u) != 0u || (wr.size % 4u) != 0u ||
                uint64_t{wr.offset} + uint64_t{wr.size} > std::numeric_limits<uint32_t>::max() ||
                (max_pc != 0u && uint64_t{wr.offset} + uint64_t{wr.size} > max_pc) ||
                (seen_stages & wr.stage_flags) != 0u) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
            seen_stages |= wr.stage_flags;
            VkPushConstantRange r{};
            r.stageFlags = static_cast<VkShaderStageFlags>(wr.stage_flags);
            r.offset = wr.offset;
            r.size = wr.size;
            ranges.push_back(r);
            tracked_ranges.push_back(VulkanResourceTable::PushRange{
                .stage_flags = wr.stage_flags,
                .offset = wr.offset,
                .size = wr.size,
            });
        }
        std::sort(tracked_ranges.begin(), tracked_ranges.end(), [](const auto& a, const auto& b) {
            if (a.offset != b.offset) {
                return a.offset < b.offset;
            }
            if (a.size != b.size) {
                return a.size < b.size;
            }
            return a.stage_flags < b.stage_flags;
        });

        VkPipelineLayoutCreateInfo ci{};
        ci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        ci.flags = static_cast<VkPipelineLayoutCreateFlags>(flags);
        ci.setLayoutCount = static_cast<uint32_t>(set_layouts.size());
        ci.pSetLayouts = set_layouts.empty() ? nullptr : set_layouts.data();
        ci.pushConstantRangeCount = static_cast<uint32_t>(ranges.size());
        ci.pPushConstantRanges = ranges.empty() ? nullptr : ranges.data();
        VkPipelineLayout layout = VK_NULL_HANDLE;
        const VkResult res = svc.vk->vkCreatePipelineLayout(svc.device, &ci, nullptr, &layout);
        if (res != VK_SUCCESS || layout == VK_NULL_HANDLE) {
            return make_reply((res != VK_SUCCESS) ? res : VK_ERROR_OUT_OF_DEVICE_MEMORY, serial);
        }
        auto pl_def = std::make_shared<VulkanResourceTable::PipelineLayoutDef>(
            VulkanResourceTable::PipelineLayoutDef{
                .push_ranges = std::move(tracked_ranges),
                .set_layouts = std::move(set_layout_defs),
            });
        const uint64_t id = table.add_pipeline_layout(allocation,
            VulkanResourceTable::PipelineLayoutEntry{
                .handle = layout,
                .def = std::move(pl_def),
            });
        VkWireWriter rw;
        (void)rw.write_pod(id);
        return rw.finish_reply(VK_SUCCESS, serial);
    }

    std::vector<uint8_t> handle_create_descriptor_pool(VkWireReader& reader, uint64_t serial) {
        uint32_t flags = 0u;
        uint32_t max_sets = 0u;
        uint32_t max_inline_blocks = 0u;
        std::vector<vk_wire::WireDescriptorPoolSize> wire_sizes;
        if (!reader.read_pod(flags) || !reader.read_pod(max_sets) ||
            !reader.read_pod(max_inline_blocks) || !reader.read_array(wire_sizes, 64u) ||
            !reader.at_end() || max_sets == 0u || max_sets > kMaxDescriptorPoolSets ||
            max_inline_blocks > 4096u || wire_sizes.empty() ||
            (flags & ~static_cast<uint32_t>(VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT)) != 0u) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }
        if (!table.can_allocate_descriptor_pool()) {
            return make_reply(VK_ERROR_OUT_OF_DEVICE_MEMORY, serial);
        }
        VulkanHandleReservation allocation(table.live_counters(), 1u);
        if (!allocation) {
            return make_reply(VK_ERROR_OUT_OF_DEVICE_MEMORY, serial);
        }
        const auto& svc = table.services();
        if (max_inline_blocks > 0u && !svc.inline_uniform_block_enabled) {
            return make_reply(VK_ERROR_FEATURE_NOT_PRESENT, serial);
        }
        std::vector<VkDescriptorPoolSize> pool_sizes;
        pool_sizes.reserve(wire_sizes.size());
        for (const auto& ws : wire_sizes) {
            if (descriptor_payload_kind_for_type(ws.type) == UINT32_MAX ||
                ws.descriptor_count == 0u ||
                ws.descriptor_count > kMaxDescriptorPoolCountPerType) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
            if (ws.type == static_cast<uint32_t>(VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK)) {
                if (!svc.inline_uniform_block_enabled) {
                    return make_reply(VK_ERROR_FEATURE_NOT_PRESENT, serial);
                }
                if ((ws.descriptor_count % 4u) != 0u || max_inline_blocks == 0u) {
                    return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                }
            }
            VkDescriptorPoolSize ps{};
            ps.type = static_cast<VkDescriptorType>(ws.type);
            ps.descriptorCount = ws.descriptor_count;
            pool_sizes.push_back(ps);
        }
        VkDescriptorPoolInlineUniformBlockCreateInfo iub_ci{};
        iub_ci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_INLINE_UNIFORM_BLOCK_CREATE_INFO;
        iub_ci.maxInlineUniformBlockBindings = max_inline_blocks;

        VkDescriptorPoolCreateInfo ci{};
        ci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        ci.pNext = (max_inline_blocks > 0u) ? &iub_ci : nullptr;
        ci.flags = static_cast<VkDescriptorPoolCreateFlags>(flags);
        ci.maxSets = max_sets;
        ci.poolSizeCount = static_cast<uint32_t>(pool_sizes.size());
        ci.pPoolSizes = pool_sizes.data();
        VkDescriptorPool pool = VK_NULL_HANDLE;
        const VkResult res = svc.vk->vkCreateDescriptorPool(svc.device, &ci, nullptr, &pool);
        if (res != VK_SUCCESS || pool == VK_NULL_HANDLE) {
            return make_reply((res != VK_SUCCESS) ? res : VK_ERROR_OUT_OF_DEVICE_MEMORY, serial);
        }
        const uint64_t id = table.add_descriptor_pool(allocation, VulkanResourceTable::DescriptorPoolEntry{
            .handle = pool,
            .allow_free_sets = (flags & VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT) != 0u,
        });
        VkWireWriter rw;
        (void)rw.write_pod(id);
        return rw.finish_reply(VK_SUCCESS, serial);
    }

    VkResult handle_destroy_descriptor_pool(VkWireReader& reader, std::unique_lock<std::mutex>& table_lock) {
        uint64_t pool_id = 0ULL;
        if (!reader.read_pod(pool_id) || !reader.at_end()) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        if (pool_id == 0ULL) {
            return VK_SUCCESS;
        }
        auto* pool = table.find_descriptor_pool(pool_id);
        if (pool == nullptr) {
            return VK_ERROR_UNKNOWN;
        }
        const uint64_t last_use = table.max_descriptor_pool_last_use_serial(pool_id);
        if (last_use > table.completed_serial()) {
            const VkResult wr = table.wait_for_serial_unlocked(table_lock, last_use);
            if (wr != VK_SUCCESS) {
                return wr;
            }
            pool = table.find_descriptor_pool(pool_id);
            if (pool == nullptr) {
                return VK_ERROR_UNKNOWN;
            }
        }
        const auto& svc = table.services();
        if (pool->handle != VK_NULL_HANDLE && svc.vk->vkDestroyDescriptorPool != nullptr) {
            svc.vk->vkDestroyDescriptorPool(svc.device, pool->handle, nullptr);
            pool->handle = VK_NULL_HANDLE;
            table.track_live_handle(-1);
        }
        (void)table.erase_descriptor_sets_for_pool(pool_id);
        (void)table.erase_descriptor_pool(pool_id);
        return VK_SUCCESS;
    }

    VkResult handle_reset_descriptor_pool(VkWireReader& reader, std::unique_lock<std::mutex>& table_lock) {
        uint64_t pool_id = 0ULL;
        uint32_t flags = 0u;
        if (!reader.read_pod(pool_id) || !reader.read_pod(flags) || !reader.at_end() || flags != 0u) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        auto* pool = table.find_descriptor_pool(pool_id);
        if (pool == nullptr || pool->handle == VK_NULL_HANDLE) {
            return VK_ERROR_UNKNOWN;
        }
        const uint64_t last_use = table.max_descriptor_pool_last_use_serial(pool_id);
        if (last_use > table.completed_serial()) {
            const VkResult wr = table.wait_for_serial_unlocked(table_lock, last_use);
            if (wr != VK_SUCCESS) {
                return wr;
            }
            pool = table.find_descriptor_pool(pool_id);
            if (pool == nullptr || pool->handle == VK_NULL_HANDLE) {
                return VK_ERROR_UNKNOWN;
            }
        }
        const auto& svc = table.services();
        const VkResult res = svc.vk->vkResetDescriptorPool(
            svc.device, pool->handle, static_cast<VkDescriptorPoolResetFlags>(flags));
        if (res == VK_SUCCESS) {
            (void)table.erase_descriptor_sets_for_pool(pool_id);
        }
        return res;
    }

    std::vector<uint8_t> handle_allocate_descriptor_sets(VkWireReader& reader, uint64_t serial) {
        uint64_t pool_id = 0ULL;
        std::vector<uint64_t> set_layout_ids;
        if (!reader.read_pod(pool_id) || !reader.read_array(set_layout_ids, 1024u) ||
            !reader.at_end() || set_layout_ids.empty()) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }
        const auto* pool = table.find_descriptor_pool(pool_id);
        if (pool == nullptr || pool->handle == VK_NULL_HANDLE) {
            return make_reply(VK_ERROR_UNKNOWN, serial);
        }
        if (!table.can_allocate_descriptor_set(set_layout_ids.size())) {
            return make_reply(VK_ERROR_OUT_OF_POOL_MEMORY, serial);
        }
        VulkanHandleReservation allocation(table.live_counters(), set_layout_ids.size());
        if (!allocation) {
            return make_reply(VK_ERROR_OUT_OF_POOL_MEMORY, serial);
        }
        std::vector<VkDescriptorSetLayout> dsls;
        std::vector<std::shared_ptr<const VulkanResourceTable::DescriptorSetLayoutDef>> dsl_defs;
        std::vector<size_t> slot_capacities;
        dsls.reserve(set_layout_ids.size());
        dsl_defs.reserve(set_layout_ids.size());
        slot_capacities.reserve(set_layout_ids.size());
        size_t available_slots = table.available_descriptor_slots();
        for (uint64_t dsl_id : set_layout_ids) {
            const auto* dsl = table.find_descriptor_set_layout(dsl_id);
            if (dsl == nullptr || dsl->handle == VK_NULL_HANDLE || !dsl->def) {
                return make_reply(VK_ERROR_UNKNOWN, serial);
            }
            size_t slot_capacity = 0u;
            for (const auto& [binding, spec] : dsl->def->bindings) {
                (void)binding;
                if (spec.descriptor_type != VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK) {
                    if (spec.descriptor_count > available_slots) {
                        return make_reply(VK_ERROR_OUT_OF_POOL_MEMORY, serial);
                    }
                    available_slots -= spec.descriptor_count;
                    slot_capacity += spec.descriptor_count;
                }
            }
            dsls.push_back(dsl->handle);
            dsl_defs.push_back(dsl->def);
            slot_capacities.push_back(slot_capacity);
        }

        const auto& svc = table.services();
        VkDescriptorSetAllocateInfo ai{};
        ai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        ai.descriptorPool = pool->handle;
        ai.descriptorSetCount = static_cast<uint32_t>(dsls.size());
        ai.pSetLayouts = dsls.data();
        std::vector<VkDescriptorSet> sets(dsls.size(), VK_NULL_HANDLE);
        const VkResult res = svc.vk->vkAllocateDescriptorSets(svc.device, &ai, sets.data());
        if (res != VK_SUCCESS) {
            return make_reply(res, serial);
        }

        std::vector<uint64_t> out_ids;
        out_ids.reserve(sets.size());
        for (size_t i = 0u; i < sets.size(); ++i) {
            out_ids.push_back(table.add_descriptor_set(allocation, VulkanResourceTable::DescriptorSetEntry{
                .handle = sets[i],
                .pool_id = pool_id,
                .layout_def = std::move(dsl_defs[i]),
                .slot_capacity = slot_capacities[i],
                .slots = {},
            }));
        }
        VkWireWriter rw;
        (void)rw.write_array<uint64_t>(out_ids);
        return rw.finish_reply(VK_SUCCESS, serial);
    }

    VkResult handle_free_descriptor_sets(VkWireReader& reader, std::unique_lock<std::mutex>& table_lock) {
        uint64_t pool_id = 0ULL;
        std::vector<uint64_t> set_ids;
        if (!reader.read_pod(pool_id) || !reader.read_array(set_ids, 1024u) || !reader.at_end()) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        for (int attempt = 0; attempt < 2; ++attempt) {
            const auto* pool = table.find_descriptor_pool(pool_id);
            if (pool == nullptr || pool->handle == VK_NULL_HANDLE) {
                return VK_ERROR_UNKNOWN;
            }
            if (!pool->allow_free_sets) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            std::vector<VkDescriptorSet> vk_sets;
            std::vector<uint64_t> valid_ids;
            std::unordered_set<uint64_t> seen;
            uint64_t max_last_use = 0ULL;
            vk_sets.reserve(set_ids.size());
            valid_ids.reserve(set_ids.size());
            for (uint64_t id : set_ids) {
                if (id == 0ULL) {
                    continue;
                }
                if (!seen.insert(id).second) {
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
                const auto* entry = table.find_descriptor_set(id);
                if (entry == nullptr || entry->handle == VK_NULL_HANDLE || entry->pool_id != pool_id) {
                    return VK_ERROR_UNKNOWN;
                }
                if (entry->last_use_serial > max_last_use) {
                    max_last_use = entry->last_use_serial;
                }
                vk_sets.push_back(entry->handle);
                valid_ids.push_back(id);
            }
            if (vk_sets.empty()) {
                return VK_SUCCESS;
            }
            if (max_last_use > table.completed_serial()) {
                const VkResult wr = table.wait_for_serial_unlocked(table_lock, max_last_use);
                if (wr != VK_SUCCESS) {
                    return wr;
                }
                continue;
            }
            const auto& svc = table.services();
            const VkResult res = svc.vk->vkFreeDescriptorSets(
                svc.device, pool->handle, static_cast<uint32_t>(vk_sets.size()), vk_sets.data());
            if (res == VK_SUCCESS) {
                for (uint64_t id : valid_ids) {
                    (void)table.erase_descriptor_set(id);
                }
                table.track_live_handle(-static_cast<int32_t>(valid_ids.size()));
            }
            return res;
        }
        return VK_ERROR_DEVICE_LOST;
    }

    [[nodiscard]] VkResult validate_descriptor_slot_against_layout(
        const VulkanResourceTable::DescriptorLayoutBindings* set_bindings,
        const VulkanResourceTable::DescriptorLayoutBindings* expected_bindings,
        uint32_t binding,
        uint32_t desc_type,
        uint32_t dst_array_elem,
        uint32_t desc_count) const noexcept {
        if (!set_bindings) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        const auto bind_it = set_bindings->find(binding);
        if (bind_it == set_bindings->end()) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        const auto& spec = bind_it->second;
        if (spec.descriptor_type != desc_type ||
            dst_array_elem > spec.descriptor_count ||
            desc_count > spec.descriptor_count - dst_array_elem ||
            (desc_type == static_cast<uint32_t>(VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK) &&
             (dst_array_elem % 4u) != 0u)) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        if (expected_bindings != nullptr) {
            const auto exp_it = expected_bindings->find(binding);
            if (exp_it == expected_bindings->end() ||
                exp_it->second.descriptor_type != spec.descriptor_type ||
                exp_it->second.immutable_sampler_ids.empty() != spec.immutable_sampler_ids.empty()) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
        }
        return VK_SUCCESS;
    }

    [[nodiscard]] VkResult read_descriptor_image_info(
        VkWireReader& reader,
        uint32_t descriptor_type,
        bool immutable_sampler,
        VkDescriptorImageInfo& out_di,
        DescriptorSlot& refs) noexcept {
        vk_wire::WireDescriptorImageInfo wi{};
        if (!reader.read_pod(wi)) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        out_di = VkDescriptorImageInfo{};
        const bool uses_sampler = !immutable_sampler && (descriptor_type == VK_DESCRIPTOR_TYPE_SAMPLER ||
            descriptor_type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER);
        if (uses_sampler) {
            const auto* s = table.find_sampler(wi.sampler_id);
            if (s == nullptr || s->handle == VK_NULL_HANDLE) {
                return VK_ERROR_UNKNOWN;
            }
            out_di.sampler = s->handle;
            refs.sampler_id = wi.sampler_id;
        }
        if (descriptor_type != VK_DESCRIPTOR_TYPE_SAMPLER) {
            const auto* v = table.find_image_view(wi.image_view_id);
            if (v == nullptr) {
                return VK_ERROR_UNKNOWN;
            }
            if (!VulkanResourceTable::is_image_view_usable(v)) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            const auto* parent_img = table.find_image(v->image_id);
            if (v->image_id != 0ULL &&
                (parent_img == nullptr || !VulkanResourceTable::is_image_usable(parent_img))) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            const auto& svc = table.services();
            if (parent_img != nullptr) {
                if (parent_img->bound_memory_id != 0ULL) {
                    if (!VulkanResourceTable::is_memory_usable(table.find_memory(parent_img->bound_memory_id))) {
                        return VK_ERROR_INITIALIZATION_FAILED;
                    }
                } else if (!parent_img->is_swapchain_image && svc.physical_device != VK_NULL_HANDLE) {
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
            }
            const bool separate_ds =
                (svc.host_caps.vk12_feature_bits & kVk12FeatSeparateDepthStencilLayouts) != 0ULL;
            const uint32_t fmt = (parent_img != nullptr) ? parent_img->host_format : v->format;
            const bool img_is_ds = is_depth_or_stencil_format(fmt);
            const bool img_has_depth = img_is_ds && !is_stencil_only_format(fmt);
            const bool img_has_stencil =
                is_stencil_only_format(fmt) || is_depth_stencil_combined_format(fmt);
            const uint32_t lay = wi.image_layout;
            bool layout_ok = false;
            const uint32_t view_eff_usage =
                (v->usage != 0u) ? v->usage : ((parent_img != nullptr) ? parent_img->usage : 0u);
            if (descriptor_type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE) {
                layout_ok = (lay == static_cast<uint32_t>(VK_IMAGE_LAYOUT_GENERAL));
                if (svc.physical_device != VK_NULL_HANDLE &&
                    ((parent_img != nullptr && (view_eff_usage & VK_IMAGE_USAGE_STORAGE_BIT) == 0u) ||
                     !v->identity_swizzle)) {
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
            } else {
                const bool is_input = (descriptor_type == VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT);
                if (svc.physical_device != VK_NULL_HANDLE && parent_img != nullptr) {
                    const uint32_t req_usage = is_input
                        ? static_cast<uint32_t>(VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT)
                        : static_cast<uint32_t>(VK_IMAGE_USAGE_SAMPLED_BIT);
                    if ((view_eff_usage & req_usage) == 0u) {
                        return VK_ERROR_INITIALIZATION_FAILED;
                    }
                    constexpr uint32_t kBothDs = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
                    if (!is_input && (v->aspect_mask & kBothDs) == kBothDs) {
                        return VK_ERROR_INITIALIZATION_FAILED;
                    }
                }
                switch (lay) {
                    case VK_IMAGE_LAYOUT_GENERAL:
                    case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
                    case VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL:
                        layout_ok = true;
                        break;
                    case VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL:
                        layout_ok = is_input;
                        break;
                    case VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL:
                    case VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL:
                    case VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_STENCIL_READ_ONLY_OPTIMAL:
                        layout_ok = img_is_ds;
                        break;
                    case VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL:
                        layout_ok = separate_ds && img_has_depth;
                        break;
                    case VK_IMAGE_LAYOUT_STENCIL_READ_ONLY_OPTIMAL:
                        layout_ok = separate_ds && img_has_stencil;
                        break;
                    default:
                        layout_ok = false;
                        break;
                }
            }
            if (!layout_ok) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            out_di.imageView = v->handle;
            refs.image_view_id = wi.image_view_id;
            refs.image_layout = sanitize_guest_image_layout(lay);
            out_di.imageLayout = static_cast<VkImageLayout>(lay);
        }
        return VK_SUCCESS;
    }

    [[nodiscard]] VkResult read_descriptor_buffer_info(
        VkWireReader& reader,
        uint32_t descriptor_type,
        VkDescriptorBufferInfo& out_db,
        DescriptorSlot& refs) noexcept {
        vk_wire::WireDescriptorBufferInfo wb{};
        if (!reader.read_pod(wb) || wb.buffer_id == 0ULL) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        const auto* b = table.find_buffer(wb.buffer_id);
        if (b == nullptr) {
            return VK_ERROR_UNKNOWN;
        }
        if (!VulkanResourceTable::is_buffer_usable(b) ||
            wb.offset >= b->size ||
            (wb.range != VK_WHOLE_SIZE &&
             (wb.range == 0ULL || wb.range > b->size - wb.offset))) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        const auto& svc = table.services();
        if (b->bound_memory_id != 0ULL) {
            if (!VulkanResourceTable::is_memory_usable(table.find_memory(b->bound_memory_id))) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
        } else if (svc.physical_device != VK_NULL_HANDLE) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        if (svc.physical_device != VK_NULL_HANDLE) {
            const bool is_uniform =
                descriptor_type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER ||
                descriptor_type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
            const bool is_storage =
                descriptor_type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER ||
                descriptor_type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC;
            if (is_uniform) {
                if ((b->usage & VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT) == 0u) {
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
                if (svc.has_device_limits) {
                    const uint64_t align = svc.device_limits.minUniformBufferOffsetAlignment;
                    if (align > 1ULL && (wb.offset % align) != 0ULL) {
                        return VK_ERROR_INITIALIZATION_FAILED;
                    }
                    const uint64_t eff_range = (wb.range == VK_WHOLE_SIZE) ? (b->size - wb.offset) : wb.range;
                    if (eff_range > svc.device_limits.maxUniformBufferRange) {
                        return VK_ERROR_INITIALIZATION_FAILED;
                    }
                }
            } else if (is_storage) {
                if ((b->usage & VK_BUFFER_USAGE_STORAGE_BUFFER_BIT) == 0u) {
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
                if (svc.has_device_limits) {
                    const uint64_t align = svc.device_limits.minStorageBufferOffsetAlignment;
                    if (align > 1ULL && (wb.offset % align) != 0ULL) {
                        return VK_ERROR_INITIALIZATION_FAILED;
                    }
                    const uint64_t eff_range = (wb.range == VK_WHOLE_SIZE) ? (b->size - wb.offset) : wb.range;
                    if (eff_range > svc.device_limits.maxStorageBufferRange) {
                        return VK_ERROR_INITIALIZATION_FAILED;
                    }
                }
            }
        }
        out_db = VkDescriptorBufferInfo{};
        out_db.buffer = b->handle;
        out_db.offset = wb.offset;
        out_db.range = wb.range;
        refs.buffer_id = wb.buffer_id;
        return VK_SUCCESS;
    }

    [[nodiscard]] VkResult read_descriptor_texel_buffer_view(
        VkWireReader& reader,
        uint32_t descriptor_type,
        VkBufferView& out_bv,
        DescriptorSlot& refs) noexcept {
        uint64_t bv_id = 0ULL;
        if (!reader.read_pod(bv_id) || bv_id == 0ULL) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        const auto* entry = table.find_buffer_view(bv_id);
        if (entry == nullptr) {
            return VK_ERROR_UNKNOWN;
        }
        if (!VulkanResourceTable::is_buffer_view_usable(entry)) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        const auto* parent_buf = table.find_buffer(entry->buffer_id);
        if (entry->buffer_id != 0ULL &&
            (parent_buf == nullptr || !VulkanResourceTable::is_buffer_usable(parent_buf))) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        if (parent_buf != nullptr) {
            if (parent_buf->bound_memory_id != 0ULL) {
                if (!VulkanResourceTable::is_memory_usable(table.find_memory(parent_buf->bound_memory_id))) {
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
            } else if (table.services().physical_device != VK_NULL_HANDLE) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
        }
        if (table.services().physical_device != VK_NULL_HANDLE && parent_buf != nullptr) {
            const uint32_t req = (descriptor_type == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER)
                ? static_cast<uint32_t>(VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT)
                : static_cast<uint32_t>(VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT);
            if ((parent_buf->usage & req) == 0u) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
        }
        out_bv = entry->handle;
        refs.buffer_view_id = bv_id;
        return VK_SUCCESS;
    }

    VkResult handle_update_descriptor_sets(VkWireReader& reader, std::unique_lock<std::mutex>& table_lock) {
        const VkWireReader initial_reader = reader;
        for (int attempt = 0; attempt < 2; ++attempt) {
            reader = initial_reader;
            uint32_t write_count = 0u;
            if (!reader.read_pod(write_count) || write_count > 1024u) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            const auto& svc = table.services();
            std::vector<VkWriteDescriptorSet> writes;
            writes.reserve(write_count);
            std::deque<std::vector<VkDescriptorImageInfo>> img_arena;
            std::deque<std::vector<VkDescriptorBufferInfo>> buf_arena;
            std::deque<std::vector<VkBufferView>> texel_arena;
            std::deque<std::vector<uint8_t>> inline_data_arena;
            std::deque<VkWriteDescriptorSetInlineUniformBlock> inline_struct_arena;
            DescriptorUpdates updates(table);
            uint64_t max_wait_serial = 0ULL;

            for (uint32_t w = 0u; w < write_count; ++w) {
                uint64_t dst_set_id = 0ULL;
                uint32_t dst_binding = 0u;
                uint32_t dst_array_elem = 0u;
                uint32_t desc_count = 0u;
                uint32_t desc_type = 0u;
                uint32_t payload_kind = 0u;
                if (!reader.read_pod(dst_set_id) || !reader.read_pod(dst_binding) ||
                    !reader.read_pod(dst_array_elem) || !reader.read_pod(desc_count) ||
                    !reader.read_pod(desc_type) || !reader.read_pod(payload_kind)) {
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
                const uint32_t expected_kind = descriptor_payload_kind_for_type(desc_type);
                if (expected_kind == UINT32_MAX || payload_kind != expected_kind) {
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
                auto* dst_set = table.find_descriptor_set(dst_set_id);
                if (dst_set == nullptr || dst_set->handle == VK_NULL_HANDLE) {
                    return VK_ERROR_UNKNOWN;
                }
                if (desc_count == 0u ||
                    (payload_kind != 3u && desc_count > 1024u) ||
                    (payload_kind == 3u && desc_count > 65536u)) {
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
                if (const VkResult sres = validate_descriptor_slot_against_layout(
                        dst_set->layout_def ? &dst_set->layout_def->bindings : nullptr, nullptr, dst_binding, desc_type,
                        dst_array_elem, desc_count);
                    sres != VK_SUCCESS) {
                    return sres;
                }
                const auto& dst_spec = dst_set->layout_def->bindings.at(dst_binding);
                if ((dst_spec.binding_flags & VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT) == 0u &&
                    dst_set->last_use_serial > max_wait_serial) {
                    max_wait_serial = dst_set->last_use_serial;
                }
                const bool immutable_sampler = !dst_spec.immutable_sampler_ids.empty();
                if ((desc_type == VK_DESCRIPTOR_TYPE_SAMPLER && immutable_sampler) ||
                    !table.immutable_samplers_live(dst_set->layout_def->bindings)) {
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
                auto track_slot = [&](uint32_t index, const DescriptorSlot& refs) {
                    updates.write(*dst_set, descriptor_slot_key(dst_binding, dst_array_elem + index), refs);
                };

                VkWriteDescriptorSet ws{};
                ws.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                ws.dstSet = dst_set->handle;
                ws.dstBinding = dst_binding;
                ws.dstArrayElement = dst_array_elem;
                ws.descriptorCount = desc_count;
                ws.descriptorType = static_cast<VkDescriptorType>(desc_type);

                if (payload_kind == 0u) {
                    auto& imgs = img_arena.emplace_back();
                    imgs.reserve(desc_count);
                    for (uint32_t i = 0u; i < desc_count; ++i) {
                        VkDescriptorImageInfo di{};
                        DescriptorSlot refs{};
                        if (const VkResult ir = read_descriptor_image_info(reader, desc_type, immutable_sampler, di, refs);
                            ir != VK_SUCCESS) {
                            return ir;
                        }
                        track_slot(i, refs);
                        imgs.push_back(di);
                    }
                    ws.pImageInfo = imgs.data();
                } else if (payload_kind == 1u) {
                    auto& bufs = buf_arena.emplace_back();
                    bufs.reserve(desc_count);
                    for (uint32_t i = 0u; i < desc_count; ++i) {
                        VkDescriptorBufferInfo db{};
                        DescriptorSlot refs{};
                        if (const VkResult br = read_descriptor_buffer_info(reader, desc_type, db, refs); br != VK_SUCCESS) {
                            return br;
                        }
                        track_slot(i, refs);
                        bufs.push_back(db);
                    }
                    ws.pBufferInfo = bufs.data();
                } else if (payload_kind == 2u) {
                    auto& views = texel_arena.emplace_back();
                    views.reserve(desc_count);
                    for (uint32_t i = 0u; i < desc_count; ++i) {
                        VkBufferView bv = VK_NULL_HANDLE;
                        DescriptorSlot refs{};
                        if (const VkResult bvr = read_descriptor_texel_buffer_view(reader, desc_type, bv, refs);
                            bvr != VK_SUCCESS) {
                            return bvr;
                        }
                        track_slot(i, refs);
                        views.push_back(bv);
                    }
                    ws.pTexelBufferView = views.data();
                } else if (payload_kind == 3u) {
                    if (!svc.inline_uniform_block_enabled) {
                        return VK_ERROR_FEATURE_NOT_PRESENT;
                    }
                    std::span<const uint8_t> inline_bytes;
                    if (!reader.read_bytes(inline_bytes, 65536u) ||
                        inline_bytes.size() != desc_count || (desc_count % 4u) != 0u) {
                        return VK_ERROR_INITIALIZATION_FAILED;
                    }
                    auto& blob = inline_data_arena.emplace_back(inline_bytes.begin(), inline_bytes.end());
                    auto& iub = inline_struct_arena.emplace_back();
                    iub.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_INLINE_UNIFORM_BLOCK;
                    iub.dataSize = desc_count;
                    iub.pData = blob.data();
                    ws.pNext = &iub;
                    (void)updates.update(*dst_set);
                } else {
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
                writes.push_back(ws);
            }

            uint32_t copy_count = 0u;
            if (!reader.read_pod(copy_count) || copy_count > 1024u) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            std::vector<VkCopyDescriptorSet> copies;
            copies.reserve(copy_count);
            for (uint32_t c = 0u; c < copy_count; ++c) {
                uint64_t src_set_id = 0ULL;
                uint32_t src_binding = 0u;
                uint32_t src_array_elem = 0u;
                uint64_t dst_set_id = 0ULL;
                uint32_t dst_binding = 0u;
                uint32_t dst_array_elem = 0u;
                uint32_t count = 0u;
                if (!reader.read_pod(src_set_id) || !reader.read_pod(src_binding) ||
                    !reader.read_pod(src_array_elem) || !reader.read_pod(dst_set_id) ||
                    !reader.read_pod(dst_binding) || !reader.read_pod(dst_array_elem) ||
                    !reader.read_pod(count)) {
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
                auto* src_set = table.find_descriptor_set(src_set_id);
                auto* dst_set = table.find_descriptor_set(dst_set_id);
                if (src_set == nullptr || src_set->handle == VK_NULL_HANDLE ||
                    dst_set == nullptr || dst_set->handle == VK_NULL_HANDLE) {
                    return VK_ERROR_UNKNOWN;
                }
                if (!src_set->layout_def || !dst_set->layout_def) {
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
                const auto src_it = src_set->layout_def->bindings.find(src_binding);
                const auto dst_it = dst_set->layout_def->bindings.find(dst_binding);
                if (src_it == src_set->layout_def->bindings.end() ||
                    dst_it == dst_set->layout_def->bindings.end() ||
                    src_it->second.descriptor_type != dst_it->second.descriptor_type ||
                    count == 0u ||
                    src_array_elem > src_it->second.descriptor_count ||
                    count > src_it->second.descriptor_count - src_array_elem ||
                    dst_array_elem > dst_it->second.descriptor_count ||
                    count > dst_it->second.descriptor_count - dst_array_elem) {
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
                if ((dst_it->second.binding_flags & VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT) == 0u &&
                    dst_set->last_use_serial > max_wait_serial) {
                    max_wait_serial = dst_set->last_use_serial;
                }
                if ((src_set == dst_set && src_binding == dst_binding &&
                     src_array_elem < dst_array_elem + count && dst_array_elem < src_array_elem + count) ||
                    (dst_it->second.descriptor_type == VK_DESCRIPTOR_TYPE_SAMPLER &&
                     !dst_it->second.immutable_sampler_ids.empty()) ||
                    !table.immutable_samplers_live(dst_set->layout_def->bindings)) {
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
                VkCopyDescriptorSet cs{};
                cs.sType = VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET;
                cs.srcSet = src_set->handle;
                cs.srcBinding = src_binding;
                cs.srcArrayElement = src_array_elem;
                cs.dstSet = dst_set->handle;
                cs.dstBinding = dst_binding;
                cs.dstArrayElement = dst_array_elem;
                cs.descriptorCount = count;
                updates.copy(*src_set, *dst_set, cs);
                copies.push_back(cs);
            }
            if (!reader.at_end()) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            if (max_wait_serial > table.completed_serial()) {
                const VkResult wr = table.wait_for_serial_unlocked(table_lock, max_wait_serial);
                if (wr != VK_SUCCESS) {
                    return wr;
                }
                continue;
            }
            svc.vk->vkUpdateDescriptorSets(
                svc.device,
                static_cast<uint32_t>(writes.size()),
                writes.empty() ? nullptr : writes.data(),
                static_cast<uint32_t>(copies.size()),
                copies.empty() ? nullptr : copies.data());
            updates.commit();
            return VK_SUCCESS;
        }
        return VK_ERROR_DEVICE_LOST;
    }

    std::vector<uint8_t> handle_create_descriptor_update_template(VkWireReader& reader, uint64_t serial) {
        uint32_t flags = 0u;
        uint32_t template_type = 0u;
        uint64_t dsl_id = 0ULL;
        uint32_t bind_point = 0u;
        uint64_t pipe_layout_id = 0ULL;
        uint32_t set = 0u;
        std::vector<vk_wire::WireDescriptorUpdateTemplateEntry> wire_entries;
        if (!reader.read_pod(flags) || !reader.read_pod(template_type) ||
            !reader.read_pod(dsl_id) || !reader.read_pod(bind_point) ||
            !reader.read_pod(pipe_layout_id) || !reader.read_pod(set) ||
            !reader.read_array(wire_entries, 1024u) || !reader.at_end() || wire_entries.empty()) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }
        if (flags != 0u ||
            template_type != static_cast<uint32_t>(VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_DESCRIPTOR_SET) ||
            dsl_id == 0ULL ||
            (bind_point != static_cast<uint32_t>(VK_PIPELINE_BIND_POINT_GRAPHICS) &&
             bind_point != static_cast<uint32_t>(VK_PIPELINE_BIND_POINT_COMPUTE))) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }
        const auto& svc = table.services();
        auto create_dut = (svc.vk->vkCreateDescriptorUpdateTemplate != nullptr)
                              ? svc.vk->vkCreateDescriptorUpdateTemplate
                              : svc.vk->vkCreateDescriptorUpdateTemplateKHR;
        if (create_dut == nullptr) {
            return make_reply(VK_ERROR_EXTENSION_NOT_PRESENT, serial);
        }
        if (!table.can_allocate_descriptor_update_template()) {
            return make_reply(VK_ERROR_OUT_OF_DEVICE_MEMORY, serial);
        }
        VulkanHandleReservation allocation(table.live_counters(), 1u);
        if (!allocation) {
            return make_reply(VK_ERROR_OUT_OF_DEVICE_MEMORY, serial);
        }

        const auto* dsl_entry = table.find_descriptor_set_layout(dsl_id);
        if (dsl_entry == nullptr || dsl_entry->handle == VK_NULL_HANDLE) {
            return make_reply(VK_ERROR_UNKNOWN, serial);
        }
        const VkDescriptorSetLayout dsl = dsl_entry->handle;
        VkPipelineLayout pipe_layout = VK_NULL_HANDLE;
        if (pipe_layout_id != 0ULL) {
            const auto* entry = table.find_pipeline_layout(pipe_layout_id);
            if (entry == nullptr) {
                return make_reply(VK_ERROR_UNKNOWN, serial);
            }
            pipe_layout = entry->handle;
        }

        std::vector<VkDescriptorUpdateTemplateEntry> vk_entries;
        std::vector<VulkanResourceTable::TemplateBindingSlot> slots;
        vk_entries.reserve(wire_entries.size());
        slots.reserve(wire_entries.size());
        size_t packed_offset = 0u;

        for (const auto& we : wire_entries) {
            if (we.descriptor_type == static_cast<uint32_t>(VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK) &&
                !svc.inline_uniform_block_enabled) {
                return make_reply(VK_ERROR_FEATURE_NOT_PRESENT, serial);
            }
            const size_t elem_size = descriptor_slot_element_size(we.descriptor_type);
            if (elem_size == 0u || we.descriptor_count == 0u ||
                (we.descriptor_type != VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK &&
                 we.descriptor_count > 1024u) ||
                (we.descriptor_type == VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK &&
                 (we.descriptor_count > 65536u || (we.descriptor_count % 4u) != 0u))) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
            if (const VkResult sres = validate_descriptor_slot_against_layout(
                    dsl_entry->def ? &dsl_entry->def->bindings : nullptr, nullptr, we.dst_binding, we.descriptor_type,
                    we.dst_array_element, we.descriptor_count);
                sres != VK_SUCCESS) {
                return make_reply(sres, serial);
            }
            // Align packed offset to 8 bytes so VkDescriptorImageInfo/BufferInfo/BufferView are aligned.
            packed_offset = (packed_offset + 7u) & ~size_t{7u};
            size_t slot_bytes = 0u;
            if (!checked_mul_size(static_cast<size_t>(we.descriptor_count), elem_size, slot_bytes)) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }

            VkDescriptorUpdateTemplateEntry ve{};
            ve.dstBinding = we.dst_binding;
            ve.dstArrayElement = we.dst_array_element;
            ve.descriptorCount = we.descriptor_count;
            ve.descriptorType = static_cast<VkDescriptorType>(we.descriptor_type);
            ve.offset = packed_offset;
            ve.stride = elem_size;
            vk_entries.push_back(ve);

            slots.push_back(VulkanResourceTable::TemplateBindingSlot{
                .dst_binding = we.dst_binding,
                .dst_array_element = we.dst_array_element,
                .descriptor_count = we.descriptor_count,
                .descriptor_type = we.descriptor_type,
                .host_offset = packed_offset,
                .host_stride = elem_size,
            });
            packed_offset += slot_bytes;
        }

        VkDescriptorUpdateTemplateCreateInfo ci{};
        ci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_UPDATE_TEMPLATE_CREATE_INFO;
        ci.flags = static_cast<VkDescriptorUpdateTemplateCreateFlags>(flags);
        ci.descriptorUpdateEntryCount = static_cast<uint32_t>(vk_entries.size());
        ci.pDescriptorUpdateEntries = vk_entries.data();
        ci.templateType = static_cast<VkDescriptorUpdateTemplateType>(template_type);
        ci.descriptorSetLayout = dsl;
        ci.pipelineBindPoint = static_cast<VkPipelineBindPoint>(bind_point);
        ci.pipelineLayout = pipe_layout;
        ci.set = set;

        VkDescriptorUpdateTemplate dut = VK_NULL_HANDLE;
        const VkResult res = create_dut(svc.device, &ci, nullptr, &dut);
        if (res != VK_SUCCESS || dut == VK_NULL_HANDLE) {
            return make_reply((res != VK_SUCCESS) ? res : VK_ERROR_OUT_OF_DEVICE_MEMORY, serial);
        }
        const uint64_t id = table.add_descriptor_update_template(allocation,
            VulkanResourceTable::DescriptorUpdateTemplateEntry{
                .handle = dut,
                .layout_def = dsl_entry->def,
                .slots = std::move(slots),
                .packed_buffer_bytes = packed_offset,
            });
        VkWireWriter rw;
        (void)rw.write_pod(id);
        return rw.finish_reply(VK_SUCCESS, serial);
    }

    VkResult handle_update_descriptor_set_with_template(
        VkWireReader& reader, std::unique_lock<std::mutex>& table_lock) {
        uint64_t set_id = 0ULL;
        uint64_t template_id = 0ULL;
        if (!reader.read_pod(set_id) || !reader.read_pod(template_id)) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        auto* set_entry = table.find_descriptor_set(set_id);
        const auto* tmpl = table.find_descriptor_update_template(template_id);
        if (set_entry == nullptr || set_entry->handle == VK_NULL_HANDLE ||
            tmpl == nullptr || tmpl->handle == VK_NULL_HANDLE) {
            return VK_ERROR_UNKNOWN;
        }
        if (!set_entry->layout_def || !tmpl->layout_def) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        if (!table.immutable_samplers_live(set_entry->layout_def->bindings)) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        bool needs_idle_wait = false;
        for (const auto& slot : tmpl->slots) {
            if (const VkResult sres = validate_descriptor_slot_against_layout(
                    &set_entry->layout_def->bindings, &tmpl->layout_def->bindings,
                    slot.dst_binding, slot.descriptor_type,
                    slot.dst_array_element, slot.descriptor_count);
                sres != VK_SUCCESS) {
                return sres;
            }
            const auto& spec = set_entry->layout_def->bindings.at(slot.dst_binding);
            if ((spec.binding_flags & VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT) == 0u) {
                needs_idle_wait = true;
            }
        }
        if (needs_idle_wait && set_entry->last_use_serial > table.completed_serial()) {
            const VkResult wr = table.wait_for_serial_unlocked(table_lock, set_entry->last_use_serial);
            if (wr != VK_SUCCESS) {
                return wr;
            }
            set_entry = table.find_descriptor_set(set_id);
            tmpl = table.find_descriptor_update_template(template_id);
            if (set_entry == nullptr || set_entry->handle == VK_NULL_HANDLE ||
                tmpl == nullptr || tmpl->handle == VK_NULL_HANDLE) {
                return VK_ERROR_UNKNOWN;
            }
            if (!set_entry->layout_def || !tmpl->layout_def ||
                !table.immutable_samplers_live(set_entry->layout_def->bindings)) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
        }
        const auto& svc = table.services();
        auto update_fn = (svc.vk->vkUpdateDescriptorSetWithTemplate != nullptr)
                             ? svc.vk->vkUpdateDescriptorSetWithTemplate
                             : svc.vk->vkUpdateDescriptorSetWithTemplateKHR;
        if (update_fn == nullptr) {
            return VK_ERROR_EXTENSION_NOT_PRESENT;
        }

        std::vector<uint8_t> packed(tmpl->packed_buffer_bytes, 0u);
        DescriptorUpdates updates(table);
        for (const auto& slot : tmpl->slots) {
            const uint32_t kind = descriptor_payload_kind_for_type(slot.descriptor_type);
            const auto& spec = set_entry->layout_def->bindings.at(slot.dst_binding);
            const bool immutable_sampler = !spec.immutable_sampler_ids.empty();
            if (slot.descriptor_type == VK_DESCRIPTOR_TYPE_SAMPLER && immutable_sampler) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            auto track_slot = [&](uint32_t index, const DescriptorSlot& refs) {
                updates.write(*set_entry,
                    descriptor_slot_key(slot.dst_binding, slot.dst_array_element + index), refs);
            };
            if (kind == 0u) {
                for (uint32_t i = 0u; i < slot.descriptor_count; ++i) {
                    VkDescriptorImageInfo di{};
                    DescriptorSlot refs{};
                    if (const VkResult ir = read_descriptor_image_info(
                            reader, slot.descriptor_type, immutable_sampler, di, refs);
                        ir != VK_SUCCESS) {
                        return ir;
                    }
                    track_slot(i, refs);
                    std::memcpy(
                        packed.data() + slot.host_offset + static_cast<size_t>(i) * slot.host_stride,
                        &di, sizeof(VkDescriptorImageInfo));
                }
            } else if (kind == 1u) {
                for (uint32_t i = 0u; i < slot.descriptor_count; ++i) {
                    VkDescriptorBufferInfo db{};
                    DescriptorSlot refs{};
                    if (const VkResult br = read_descriptor_buffer_info(reader, slot.descriptor_type, db, refs); br != VK_SUCCESS) {
                        return br;
                    }
                    track_slot(i, refs);
                    std::memcpy(
                        packed.data() + slot.host_offset + static_cast<size_t>(i) * slot.host_stride,
                        &db, sizeof(VkDescriptorBufferInfo));
                }
            } else if (kind == 2u) {
                for (uint32_t i = 0u; i < slot.descriptor_count; ++i) {
                    VkBufferView bv = VK_NULL_HANDLE;
                    DescriptorSlot refs{};
                    if (const VkResult bvr = read_descriptor_texel_buffer_view(
                            reader, slot.descriptor_type, bv, refs);
                        bvr != VK_SUCCESS) {
                        return bvr;
                    }
                    track_slot(i, refs);
                    std::memcpy(
                        packed.data() + slot.host_offset + static_cast<size_t>(i) * slot.host_stride,
                        &bv, sizeof(VkBufferView));
                }
            } else if (kind == 3u) {
                if (!svc.inline_uniform_block_enabled) {
                    return VK_ERROR_FEATURE_NOT_PRESENT;
                }
                std::span<const uint8_t> inline_bytes;
                if (!reader.read_bytes(inline_bytes, 65536u) ||
                    inline_bytes.size() != slot.descriptor_count ||
                    (slot.descriptor_count % 4u) != 0u) {
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
                if (!inline_bytes.empty()) {
                    std::memcpy(packed.data() + slot.host_offset, inline_bytes.data(), inline_bytes.size());
                }
                (void)updates.update(*set_entry);
            } else {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
        }
        if (!reader.at_end()) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        update_fn(svc.device, set_entry->handle, tmpl->handle, packed.data());
        updates.commit();
        return VK_SUCCESS;
    }

    static bool is_valid_stencil_only_layout(uint32_t layout, bool allow_undefined_preinit) noexcept {
        switch (layout) {
            case VK_IMAGE_LAYOUT_UNDEFINED:
            case VK_IMAGE_LAYOUT_PREINITIALIZED:
                return allow_undefined_preinit;
            case VK_IMAGE_LAYOUT_GENERAL:
            case VK_IMAGE_LAYOUT_STENCIL_ATTACHMENT_OPTIMAL:
            case VK_IMAGE_LAYOUT_STENCIL_READ_ONLY_OPTIMAL:
            case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
            case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
            case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
            case VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL:
            case VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL:
                return true;
            default:
                return false;
        }
    }

    static bool is_valid_rp_image_layout(uint32_t layout, bool allow_undefined_preinit) noexcept {
        switch (layout) {
            case VK_IMAGE_LAYOUT_UNDEFINED:
            case VK_IMAGE_LAYOUT_PREINITIALIZED:
                return allow_undefined_preinit;
            case VK_IMAGE_LAYOUT_GENERAL:
            case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
            case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
            case VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL:
            case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
            case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
            case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
            case VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL:
            case VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_STENCIL_READ_ONLY_OPTIMAL:
            case VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL:
            case VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL:
            case VK_IMAGE_LAYOUT_STENCIL_ATTACHMENT_OPTIMAL:
            case VK_IMAGE_LAYOUT_STENCIL_READ_ONLY_OPTIMAL:
            case VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL:
            case VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL:
                return true;
            default:
                return false;
        }
    }

    static bool is_depth_only_format(uint32_t fmt) noexcept {
        return fmt == static_cast<uint32_t>(VK_FORMAT_D16_UNORM) ||
               fmt == static_cast<uint32_t>(VK_FORMAT_X8_D24_UNORM_PACK32) ||
               fmt == static_cast<uint32_t>(VK_FORMAT_D32_SFLOAT);
    }

    static bool is_stencil_only_format(uint32_t fmt) noexcept {
        return fmt == static_cast<uint32_t>(VK_FORMAT_S8_UINT);
    }

    static bool is_depth_stencil_combined_format(uint32_t fmt) noexcept {
        return fmt == static_cast<uint32_t>(VK_FORMAT_D16_UNORM_S8_UINT) ||
               fmt == static_cast<uint32_t>(VK_FORMAT_D24_UNORM_S8_UINT) ||
               fmt == static_cast<uint32_t>(VK_FORMAT_D32_SFLOAT_S8_UINT);
    }

    static bool is_depth_or_stencil_format(uint32_t fmt) noexcept {
        return is_depth_only_format(fmt) || is_stencil_only_format(fmt) ||
               is_depth_stencil_combined_format(fmt);
    }

    static bool is_valid_single_sample_count(uint32_t samples) noexcept {
        switch (samples) {
            case VK_SAMPLE_COUNT_1_BIT:
            case VK_SAMPLE_COUNT_2_BIT:
            case VK_SAMPLE_COUNT_4_BIT:
            case VK_SAMPLE_COUNT_8_BIT:
            case VK_SAMPLE_COUNT_16_BIT:
            case VK_SAMPLE_COUNT_32_BIT:
            case VK_SAMPLE_COUNT_64_BIT:
                return true;
            default:
                return false;
        }
    }

    static bool is_valid_attachment_load_op(uint32_t op) noexcept {
        return op == static_cast<uint32_t>(VK_ATTACHMENT_LOAD_OP_LOAD) ||
               op == static_cast<uint32_t>(VK_ATTACHMENT_LOAD_OP_CLEAR) ||
               op == static_cast<uint32_t>(VK_ATTACHMENT_LOAD_OP_DONT_CARE);
    }

    static bool is_valid_attachment_store_op(uint32_t op) noexcept {
        return op == static_cast<uint32_t>(VK_ATTACHMENT_STORE_OP_STORE) ||
               op == static_cast<uint32_t>(VK_ATTACHMENT_STORE_OP_DONT_CARE);
    }

    static bool is_valid_rp_attachment_format(uint32_t fmt) noexcept {
        return fmt > static_cast<uint32_t>(VK_FORMAT_UNDEFINED) &&
               fmt <= static_cast<uint32_t>(VK_FORMAT_ASTC_12x12_SRGB_BLOCK);
    }

    static bool validate_rp_attachment_common(
        uint32_t att_flags,
        uint32_t format,
        uint32_t samples,
        uint32_t load_op,
        uint32_t store_op,
        uint32_t stencil_load_op,
        uint32_t stencil_store_op,
        uint32_t clean_init,
        uint32_t clean_final,
        bool separate_ds_enabled,
        bool has_stencil_layout) noexcept {
        if ((att_flags & ~static_cast<uint32_t>(VK_ATTACHMENT_DESCRIPTION_MAY_ALIAS_BIT)) != 0u ||
            !is_valid_rp_attachment_format(format) ||
            !is_valid_single_sample_count(samples) ||
            !is_valid_attachment_load_op(load_op) ||
            !is_valid_attachment_store_op(store_op) ||
            !is_valid_attachment_load_op(stencil_load_op) ||
            !is_valid_attachment_store_op(stencil_store_op) ||
            !is_valid_rp_image_layout(clean_init, true) ||
            !is_valid_rp_image_layout(clean_final, false)) {
            return false;
        }
        const bool is_ds = is_depth_or_stencil_format(format);
        const bool is_combined = is_depth_stencil_combined_format(format);
        const bool is_stencil_only = is_stencil_only_format(format);
        const bool is_depth_only = is_ds && !is_combined && !is_stencil_only;
        const bool has_stencil = is_stencil_only || is_combined;
        const auto is_depth_sep = [](uint32_t l) noexcept {
            return l == VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL ||
                   l == VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL;
        };
        const auto is_stencil_sep = [](uint32_t l) noexcept {
            return l == VK_IMAGE_LAYOUT_STENCIL_ATTACHMENT_OPTIMAL ||
                   l == VK_IMAGE_LAYOUT_STENCIL_READ_ONLY_OPTIMAL;
        };
        const auto is_sep_layout = [&](uint32_t l) noexcept {
            return is_depth_sep(l) || is_stencil_sep(l);
        };
        if (!separate_ds_enabled && (is_sep_layout(clean_init) || is_sep_layout(clean_final))) {
            return false;
        }
        if (is_ds && (clean_init == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL ||
                      clean_final == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL)) {
            return false;
        }
        if (is_combined) {
            if (is_stencil_sep(clean_init) || is_stencil_sep(clean_final)) {
                return false;
            }
            if (!has_stencil_layout && (is_depth_sep(clean_init) || is_depth_sep(clean_final))) {
                return false;
            }
        } else if (is_depth_only) {
            if (is_stencil_sep(clean_init) || is_stencil_sep(clean_final)) {
                return false;
            }
        } else if (is_stencil_only) {
            if (is_depth_sep(clean_init) || is_depth_sep(clean_final)) {
                return false;
            }
        }
        if (!is_ds && (clean_init == VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL ||
                       clean_init == VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL ||
                       clean_init == VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL ||
                       clean_init == VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_STENCIL_READ_ONLY_OPTIMAL ||
                       is_sep_layout(clean_init) ||
                       clean_final == VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL ||
                       clean_final == VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL ||
                       clean_final == VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL ||
                       clean_final == VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_STENCIL_READ_ONLY_OPTIMAL ||
                       is_sep_layout(clean_final))) {
            return false;
        }
        if (has_stencil_layout && !has_stencil) {
            return false;
        }
        return true;
    }

    static uint32_t allowed_rp_access_for_stage(uint32_t stage_mask) noexcept {
        constexpr uint32_t kShaderAccess =
            VK_ACCESS_UNIFORM_READ_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        constexpr uint32_t kGraphicsAccess =
            VK_ACCESS_INDIRECT_COMMAND_READ_BIT |
            VK_ACCESS_INDEX_READ_BIT |
            VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT |
            kShaderAccess |
            VK_ACCESS_INPUT_ATTACHMENT_READ_BIT |
            VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
            VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
            VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
            VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
            VK_ACCESS_MEMORY_READ_BIT |
            VK_ACCESS_MEMORY_WRITE_BIT;
        constexpr uint32_t kAllCmdAccess =
            kGraphicsAccess | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
        uint32_t allowed = 0u;
        if ((stage_mask & VK_PIPELINE_STAGE_ALL_COMMANDS_BIT) != 0u) {
            allowed |= kAllCmdAccess;
        }
        if ((stage_mask & VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT) != 0u) {
            allowed |= kGraphicsAccess;
        }
        if ((stage_mask & VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT) != 0u) {
            allowed |= VK_ACCESS_INDIRECT_COMMAND_READ_BIT;
        }
        if ((stage_mask & VK_PIPELINE_STAGE_VERTEX_INPUT_BIT) != 0u) {
            allowed |= VK_ACCESS_INDEX_READ_BIT | VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT;
        }
        constexpr uint32_t kAnyShaderStage =
            VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
            VK_PIPELINE_STAGE_TESSELLATION_CONTROL_SHADER_BIT |
            VK_PIPELINE_STAGE_TESSELLATION_EVALUATION_SHADER_BIT |
            VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT |
            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
        if ((stage_mask & kAnyShaderStage) != 0u) {
            allowed |= kShaderAccess;
        }
        if ((stage_mask & VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT) != 0u) {
            allowed |= VK_ACCESS_INPUT_ATTACHMENT_READ_BIT;
        }
        if ((stage_mask & (VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                           VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT)) != 0u) {
            allowed |= VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                       VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        }
        if ((stage_mask & VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT) != 0u) {
            allowed |= VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        }
        if ((stage_mask & VK_PIPELINE_STAGE_TRANSFER_BIT) != 0u) {
            allowed |= VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
        }
        if ((stage_mask & VK_PIPELINE_STAGE_HOST_BIT) != 0u) {
            allowed |= VK_ACCESS_HOST_READ_BIT | VK_ACCESS_HOST_WRITE_BIT;
        }
        if ((stage_mask & ~(VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT |
                            VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT)) != 0u) {
            allowed |= VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        }
        return allowed;
    }

    static bool validate_rp_subpass_dependency(
        uint32_t src_subpass,
        uint32_t dst_subpass,
        uint32_t src_stage_mask,
        uint32_t dst_stage_mask,
        uint32_t src_access_mask,
        uint32_t dst_access_mask,
        uint32_t dep_flags,
        uint32_t subpass_count,
        uint64_t feature_bits) noexcept {
        constexpr uint32_t kAllowedDepFlags =
            VK_DEPENDENCY_BY_REGION_BIT | VK_DEPENDENCY_DEVICE_GROUP_BIT | VK_DEPENDENCY_VIEW_LOCAL_BIT;
        constexpr uint32_t kCoreStageMask = 0x0001FFFFu;
        constexpr uint32_t kCoreAccessMask = 0x0001FFFFu;
        constexpr uint32_t kTessStageBits =
            VK_PIPELINE_STAGE_TESSELLATION_CONTROL_SHADER_BIT |
            VK_PIPELINE_STAGE_TESSELLATION_EVALUATION_SHADER_BIT;
        constexpr uint32_t kNonGraphicsStages =
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
            VK_PIPELINE_STAGE_TRANSFER_BIT |
            VK_PIPELINE_STAGE_HOST_BIT;
        constexpr uint32_t kFramebufferSpaceStages =
            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
            VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
            VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT |
            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        if (src_stage_mask == 0u || dst_stage_mask == 0u ||
            (dep_flags & ~kAllowedDepFlags) != 0u ||
            (src_stage_mask & ~kCoreStageMask) != 0u ||
            (dst_stage_mask & ~kCoreStageMask) != 0u ||
            (src_access_mask & ~kCoreAccessMask) != 0u ||
            (dst_access_mask & ~kCoreAccessMask) != 0u) {
            return false;
        }
        if ((feature_bits & kVkFeatGeometryShader) == 0ULL &&
            (((src_stage_mask | dst_stage_mask) & VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT) != 0u)) {
            return false;
        }
        if ((feature_bits & kVkFeatTessellationShader) == 0ULL &&
            (((src_stage_mask | dst_stage_mask) & kTessStageBits) != 0u)) {
            return false;
        }
        if ((src_access_mask & ~allowed_rp_access_for_stage(src_stage_mask)) != 0u ||
            (dst_access_mask & ~allowed_rp_access_for_stage(dst_stage_mask)) != 0u) {
            return false;
        }
        const bool src_ext = (src_subpass == VK_SUBPASS_EXTERNAL);
        const bool dst_ext = (dst_subpass == VK_SUBPASS_EXTERNAL);
        if (src_ext && dst_ext) {
            return false;
        }
        if (!src_ext) {
            if (src_subpass >= subpass_count || (src_stage_mask & kNonGraphicsStages) != 0u) {
                return false;
            }
        }
        if (!dst_ext) {
            if (dst_subpass >= subpass_count || (dst_stage_mask & kNonGraphicsStages) != 0u) {
                return false;
            }
        }
        if (!src_ext && !dst_ext && src_subpass > dst_subpass) {
            return false;
        }
        if (!src_ext && !dst_ext && src_subpass == dst_subpass) {
            constexpr uint32_t kStageOrder[] = {
                VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT,
                VK_PIPELINE_STAGE_VERTEX_INPUT_BIT,
                VK_PIPELINE_STAGE_VERTEX_SHADER_BIT,
                VK_PIPELINE_STAGE_TESSELLATION_CONTROL_SHADER_BIT,
                VK_PIPELINE_STAGE_TESSELLATION_EVALUATION_SHADER_BIT,
                VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT,
                VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT,
                VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
                VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
            };
            const uint32_t eff_src =
                ((src_stage_mask & (VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_ALL_COMMANDS_BIT)) != 0u)
                    ? (src_stage_mask | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT)
                    : src_stage_mask;
            const uint32_t eff_dst =
                ((dst_stage_mask & (VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_ALL_COMMANDS_BIT)) != 0u)
                    ? (dst_stage_mask | VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT)
                    : dst_stage_mask;
            int max_src_ord = -1;
            int min_dst_ord = 100;
            for (int idx = 0; idx < static_cast<int>(std::size(kStageOrder)); ++idx) {
                if ((eff_src & kStageOrder[idx]) != 0u) {
                    max_src_ord = idx;
                }
                if ((eff_dst & kStageOrder[idx]) != 0u && idx < min_dst_ord) {
                    min_dst_ord = idx;
                }
            }
            if (max_src_ord >= 0 && min_dst_ord < 100 && max_src_ord > min_dst_ord) {
                return false;
            }
            if ((eff_src & kFramebufferSpaceStages) != 0u &&
                ((eff_dst & ~kFramebufferSpaceStages) != 0u ||
                 (dep_flags & VK_DEPENDENCY_BY_REGION_BIT) == 0u)) {
                return false;
            }
        }
        if ((src_ext || dst_ext) && (dep_flags & VK_DEPENDENCY_VIEW_LOCAL_BIT) != 0u) {
            return false;
        }
        return true;
    }

    std::vector<uint8_t> handle_create_render_pass(VkWireReader& reader, uint64_t serial) {
        const auto& svc = table.services();
        const bool separate_ds_enabled =
            (svc.host_caps.vk12_feature_bits & kVk12FeatSeparateDepthStencilLayouts) != 0ULL;
        uint32_t flags = 0u;
        std::vector<vk_wire::WireAttachmentDescription> wire_atts;
        uint32_t subpass_count = 0u;
        if (!reader.read_pod(flags) || flags != 0u ||
            !reader.read_array(wire_atts, kMaxRenderPassAttachments) ||
            !reader.read_pod(subpass_count) ||
            subpass_count == 0u || subpass_count > kMaxRenderPassSubpasses) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }
        if (!table.can_allocate_render_pass()) {
            return make_reply(VK_ERROR_OUT_OF_DEVICE_MEMORY, serial);
        }
        VulkanHandleReservation allocation(table.live_counters(), 1u);
        if (!allocation) {
            return make_reply(VK_ERROR_OUT_OF_DEVICE_MEMORY, serial);
        }

        std::vector<VkAttachmentDescription> atts;
        std::vector<uint32_t> init_layouts;
        std::vector<uint32_t> final_layouts;
        std::vector<uint32_t> att_formats;
        std::vector<uint32_t> att_samples;
        std::vector<uint32_t> att_flags;
        uint32_t min_clear_values = 0u;
        atts.reserve(wire_atts.size());
        init_layouts.reserve(wire_atts.size());
        final_layouts.reserve(wire_atts.size());
        att_formats.reserve(wire_atts.size());
        att_samples.reserve(wire_atts.size());
        att_flags.reserve(wire_atts.size());
        for (size_t att_idx = 0u; att_idx < wire_atts.size(); ++att_idx) {
            const auto& wa = wire_atts[att_idx];
            const uint32_t clean_init = sanitize_guest_image_layout(wa.initial_layout);
            const uint32_t clean_final = sanitize_guest_image_layout(wa.final_layout);
            if (!validate_rp_attachment_common(
                    wa.flags, wa.format, wa.samples, wa.load_op, wa.store_op,
                    wa.stencil_load_op, wa.stencil_store_op, clean_init, clean_final,
                    separate_ds_enabled, false)) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
            const bool is_stencil_only = is_stencil_only_format(wa.format);
            const bool has_stencil = is_stencil_only || is_depth_stencil_combined_format(wa.format);
            if ((!is_stencil_only && wa.load_op == VK_ATTACHMENT_LOAD_OP_CLEAR) ||
                (has_stencil && wa.stencil_load_op == VK_ATTACHMENT_LOAD_OP_CLEAR)) {
                min_clear_values = static_cast<uint32_t>(att_idx + 1u);
            }
            if (svc.physical_device != VK_NULL_HANDLE &&
                clean_init == VK_IMAGE_LAYOUT_UNDEFINED) {
                if ((!is_stencil_only && wa.load_op == VK_ATTACHMENT_LOAD_OP_LOAD) ||
                    (has_stencil && wa.stencil_load_op == VK_ATTACHMENT_LOAD_OP_LOAD)) {
                    return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                }
            }
            VkAttachmentDescription a{};
            a.flags = static_cast<VkAttachmentDescriptionFlags>(wa.flags);
            a.format = static_cast<VkFormat>(wa.format);
            a.samples = static_cast<VkSampleCountFlagBits>(wa.samples);
            a.loadOp = static_cast<VkAttachmentLoadOp>(wa.load_op);
            a.storeOp = static_cast<VkAttachmentStoreOp>(wa.store_op);
            a.stencilLoadOp = static_cast<VkAttachmentLoadOp>(wa.stencil_load_op);
            a.stencilStoreOp = static_cast<VkAttachmentStoreOp>(wa.stencil_store_op);
            a.initialLayout = static_cast<VkImageLayout>(clean_init);
            a.finalLayout = static_cast<VkImageLayout>(clean_final);
            atts.push_back(a);
            init_layouts.push_back(clean_init);
            final_layouts.push_back(clean_final);
            att_formats.push_back(wa.format);
            att_samples.push_back(wa.samples);
            att_flags.push_back(wa.flags);
        }

        std::deque<std::vector<VkAttachmentReference>> ref_arena;
        std::deque<VkAttachmentReference> ds_arena;
        std::deque<std::vector<uint32_t>> preserve_arena;
        std::vector<VkSubpassDescription> subpasses;
        std::vector<VulkanResourceTable::RenderPassSubpassMeta> subpass_metas;
        std::vector<VulkanResourceTable::SubpassCompatSig> subpass_compat;
        std::vector<uint32_t> att_required_usage(wire_atts.size(), 0u);
        std::vector<bool> att_seen(wire_atts.size(), false);
        subpasses.reserve(subpass_count);
        subpass_metas.reserve(subpass_count);
        subpass_compat.reserve(subpass_count);

        auto fmt_has_potential_feature = [&](uint32_t fmt, VkFormatFeatureFlags req) noexcept -> bool {
            if (svc.physical_device == VK_NULL_HANDLE ||
                svc.vk->vkGetPhysicalDeviceFormatProperties == nullptr) {
                return true;
            }
            VkFormatProperties fp{};
            svc.vk->vkGetPhysicalDeviceFormatProperties(
                svc.physical_device, static_cast<VkFormat>(fmt), &fp);
            return ((fp.optimalTilingFeatures | fp.linearTilingFeatures) & req) != 0u;
        };

        auto validate_ref = [&](uint32_t att_idx, uint32_t layout, bool is_color, bool is_ds) noexcept -> bool {
            const uint32_t clean = sanitize_guest_image_layout(layout);
            if (!is_valid_rp_image_layout(clean, att_idx == VK_ATTACHMENT_UNUSED)) {
                return false;
            }
            const bool clean_depth_sep =
                (clean == VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL ||
                 clean == VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL);
            const bool clean_stencil_sep =
                (clean == VK_IMAGE_LAYOUT_STENCIL_ATTACHMENT_OPTIMAL ||
                 clean == VK_IMAGE_LAYOUT_STENCIL_READ_ONLY_OPTIMAL);
            if (!separate_ds_enabled && (clean_depth_sep || clean_stencil_sep)) {
                return false;
            }
            if (att_idx == VK_ATTACHMENT_UNUSED) {
                return true;
            }
            if (att_idx >= wire_atts.size()) {
                return false;
            }
            const uint32_t fmt = wire_atts[att_idx].format;
            const bool att_is_ds = is_depth_or_stencil_format(fmt);
            const bool att_combined = is_depth_stencil_combined_format(fmt);
            const bool att_stencil_only = is_stencil_only_format(fmt);
            const bool att_depth_only = att_is_ds && !att_combined && !att_stencil_only;
            if (!att_is_ds && (clean_depth_sep || clean_stencil_sep ||
                               clean == VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL ||
                               clean == VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL ||
                               clean == VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL ||
                               clean == VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_STENCIL_READ_ONLY_OPTIMAL)) {
                return false;
            }
            if (att_combined && (clean_stencil_sep || clean_depth_sep)) {
                return false;
            }
            if (att_depth_only && clean_stencil_sep) {
                return false;
            }
            if (att_stencil_only && clean_depth_sep) {
                return false;
            }
            if (is_color) {
                if (att_is_ds ||
                    (clean != VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL &&
                     clean != VK_IMAGE_LAYOUT_GENERAL &&
                     clean != VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL) ||
                    !fmt_has_potential_feature(fmt, VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)) {
                    return false;
                }
            }
            if (is_ds) {
                if (!att_is_ds ||
                    clean == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL ||
                    clean == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL ||
                    clean == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL ||
                    clean == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL ||
                    !fmt_has_potential_feature(fmt, VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT)) {
                    return false;
                }
            }
            if (!is_color && !is_ds) {
                if (clean == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL ||
                    clean == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL ||
                    (att_is_ds && clean == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL)) {
                    return false;
                }
            }
            return true;
        };

        auto to_refs = [&](const std::vector<vk_wire::WireAttachmentRef>& src,
                           std::vector<VkAttachmentReference>& dst,
                           bool is_color) -> bool {
            dst.clear();
            dst.reserve(src.size());
            for (const auto& r : src) {
                if (!validate_ref(r.attachment, r.layout, is_color, false)) {
                    return false;
                }
                dst.push_back(VkAttachmentReference{
                    r.attachment,
                    static_cast<VkImageLayout>(sanitize_guest_image_layout(r.layout))});
            }
            return true;
        };

        for (uint32_t i = 0u; i < subpass_count; ++i) {
            uint32_t sp_flags = 0u;
            uint32_t bind_point = 0u;
            std::vector<vk_wire::WireAttachmentRef> w_inputs;
            std::vector<vk_wire::WireAttachmentRef> w_colors;
            std::vector<vk_wire::WireAttachmentRef> w_resolves;
            uint32_t has_ds = 0u;
            vk_wire::WireAttachmentRef w_ds{};
            std::vector<uint32_t> preserve;
            if (!reader.read_pod(sp_flags) || sp_flags != 0u ||
                !reader.read_pod(bind_point) ||
                bind_point != static_cast<uint32_t>(VK_PIPELINE_BIND_POINT_GRAPHICS) ||
                !reader.read_array(w_inputs, kMaxRenderPassAttachments) ||
                !reader.read_array(w_colors, kMaxRenderPassAttachments) ||
                !reader.read_array(w_resolves, kMaxRenderPassAttachments) ||
                !reader.read_pod(has_ds) || !reader.read_pod(w_ds) ||
                !reader.read_array(preserve, kMaxRenderPassAttachments)) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
            if (!w_resolves.empty() && w_resolves.size() != w_colors.size()) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
            if (svc.has_device_limits && w_colors.size() > svc.device_limits.maxColorAttachments) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
            auto& inputs = ref_arena.emplace_back();
            auto& colors = ref_arena.emplace_back();
            auto& resolves = ref_arena.emplace_back();
            if (!to_refs(w_inputs, inputs, false) ||
                !to_refs(w_colors, colors, true) ||
                !to_refs(w_resolves, resolves, true)) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
            uint32_t sp_samples = 0u;
            for (const auto& cref : colors) {
                if (cref.attachment != VK_ATTACHMENT_UNUSED) {
                    const uint32_t s = wire_atts[cref.attachment].samples;
                    if (sp_samples == 0u) {
                        sp_samples = s;
                    } else if (sp_samples != s) {
                        return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                    }
                }
            }
            for (size_t k = 0u; k < resolves.size(); ++k) {
                if (resolves[k].attachment != VK_ATTACHMENT_UNUSED) {
                    if (colors[k].attachment == VK_ATTACHMENT_UNUSED ||
                        wire_atts[colors[k].attachment].samples <= VK_SAMPLE_COUNT_1_BIT ||
                        wire_atts[resolves[k].attachment].samples != VK_SAMPLE_COUNT_1_BIT ||
                        wire_atts[colors[k].attachment].format != wire_atts[resolves[k].attachment].format) {
                        return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                    }
                }
            }
            if (has_ds != 0u && !validate_ref(w_ds.attachment, w_ds.layout, false, true)) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
            const bool sp_has_ds = (has_ds != 0u && w_ds.attachment != VK_ATTACHMENT_UNUSED);
            if (sp_has_ds) {
                const uint32_t s = wire_atts[w_ds.attachment].samples;
                if (sp_samples == 0u) {
                    sp_samples = s;
                } else if (sp_samples != s) {
                    return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                }
            }
            std::unordered_set<uint32_t> sp_used_atts;
            std::vector<VulkanResourceTable::SubpassAttachmentLayout> sp_att_layouts;
            auto first_use_clear_ok = [&](uint32_t att_idx, uint32_t lay) noexcept -> bool {
                if (att_idx == VK_ATTACHMENT_UNUSED || att_idx >= wire_atts.size() || att_seen[att_idx]) {
                    return true;
                }
                const auto& wa = wire_atts[att_idx];
                const bool is_ro =
                    lay == static_cast<uint32_t>(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) ||
                    lay == static_cast<uint32_t>(VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL) ||
                    lay == static_cast<uint32_t>(VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL) ||
                    lay == static_cast<uint32_t>(VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL) ||
                    lay == static_cast<uint32_t>(VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL);
                if (wa.load_op == static_cast<uint32_t>(VK_ATTACHMENT_LOAD_OP_CLEAR) && is_ro) {
                    return false;
                }
                if (wa.stencil_load_op == static_cast<uint32_t>(VK_ATTACHMENT_LOAD_OP_CLEAR)) {
                    const bool is_s_ro =
                        lay == static_cast<uint32_t>(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) ||
                        lay == static_cast<uint32_t>(VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL) ||
                        lay == static_cast<uint32_t>(VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_STENCIL_READ_ONLY_OPTIMAL) ||
                        lay == static_cast<uint32_t>(VK_IMAGE_LAYOUT_STENCIL_READ_ONLY_OPTIMAL) ||
                        lay == static_cast<uint32_t>(VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL);
                    if (is_s_ro) {
                        return false;
                    }
                }
                return true;
            };
            for (const auto& r : inputs) {
                if (r.attachment != VK_ATTACHMENT_UNUSED) {
                    const uint32_t rlay = static_cast<uint32_t>(r.layout);
                    if (!first_use_clear_ok(r.attachment, rlay)) {
                        return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                    }
                    sp_used_atts.insert(r.attachment);
                    att_required_usage[r.attachment] |= VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT;
                    sp_att_layouts.push_back(VulkanResourceTable::SubpassAttachmentLayout{
                        .attachment = r.attachment,
                        .layout = rlay,
                    });
                }
            }
            for (const auto& r : colors) {
                if (r.attachment != VK_ATTACHMENT_UNUSED) {
                    const uint32_t rlay = static_cast<uint32_t>(r.layout);
                    if (!first_use_clear_ok(r.attachment, rlay)) {
                        return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                    }
                    sp_used_atts.insert(r.attachment);
                    att_required_usage[r.attachment] |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
                    sp_att_layouts.push_back(VulkanResourceTable::SubpassAttachmentLayout{
                        .attachment = r.attachment,
                        .layout = rlay,
                    });
                }
            }
            for (const auto& r : resolves) {
                if (r.attachment != VK_ATTACHMENT_UNUSED) {
                    const uint32_t rlay = static_cast<uint32_t>(r.layout);
                    if (!first_use_clear_ok(r.attachment, rlay)) {
                        return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                    }
                    sp_used_atts.insert(r.attachment);
                    att_required_usage[r.attachment] |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
                    sp_att_layouts.push_back(VulkanResourceTable::SubpassAttachmentLayout{
                        .attachment = r.attachment,
                        .layout = rlay,
                    });
                }
            }
            if (sp_has_ds) {
                const uint32_t dslay = sanitize_guest_image_layout(w_ds.layout);
                if (!first_use_clear_ok(w_ds.attachment, dslay)) {
                    return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                }
                sp_used_atts.insert(w_ds.attachment);
                att_required_usage[w_ds.attachment] |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
                sp_att_layouts.push_back(VulkanResourceTable::SubpassAttachmentLayout{
                    .attachment = w_ds.attachment,
                    .layout = dslay,
                });
            }
            for (uint32_t a : sp_used_atts) {
                if (a < att_seen.size()) {
                    att_seen[a] = true;
                }
            }
            std::unordered_set<uint32_t> seen_pres;
            for (uint32_t p_att : preserve) {
                if (p_att >= wire_atts.size() || sp_used_atts.contains(p_att) || !seen_pres.insert(p_att).second) {
                    return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                }
            }
            auto& pres = preserve_arena.emplace_back(std::move(preserve));

            VkSubpassDescription sp{};
            sp.flags = static_cast<VkSubpassDescriptionFlags>(sp_flags);
            sp.pipelineBindPoint = static_cast<VkPipelineBindPoint>(bind_point);
            sp.inputAttachmentCount = static_cast<uint32_t>(inputs.size());
            sp.pInputAttachments = inputs.empty() ? nullptr : inputs.data();
            sp.colorAttachmentCount = static_cast<uint32_t>(colors.size());
            sp.pColorAttachments = colors.empty() ? nullptr : colors.data();
            sp.pResolveAttachments = resolves.empty() ? nullptr : resolves.data();
            if (has_ds != 0u) {
                auto& ds_ref = ds_arena.emplace_back(VkAttachmentReference{
                    w_ds.attachment,
                    static_cast<VkImageLayout>(sanitize_guest_image_layout(w_ds.layout))});
                sp.pDepthStencilAttachment = &ds_ref;
            }
            sp.preserveAttachmentCount = static_cast<uint32_t>(pres.size());
            sp.pPreserveAttachments = pres.empty() ? nullptr : pres.data();
            subpasses.push_back(sp);
            VulkanResourceTable::SubpassCompatSig sc{};
            sc.flags = sp_flags;
            sc.inputs.reserve(inputs.size());
            for (const auto& r : inputs) sc.inputs.push_back(r.attachment);
            sc.colors.reserve(colors.size());
            for (const auto& r : colors) sc.colors.push_back(r.attachment);
            sc.resolves.reserve(resolves.size());
            for (const auto& r : resolves) sc.resolves.push_back(r.attachment);
            if (std::all_of(sc.resolves.begin(), sc.resolves.end(),
                            [](uint32_t idx) noexcept { return idx == VK_ATTACHMENT_UNUSED; })) {
                sc.resolves.clear();
            }
            sc.depth_stencil = sp_has_ds ? w_ds.attachment : VK_ATTACHMENT_UNUSED;
            sc.preserve = pres;
            subpass_compat.push_back(std::move(sc));
            subpass_metas.push_back(VulkanResourceTable::RenderPassSubpassMeta{
                .color_attachment_count = static_cast<uint32_t>(colors.size()),
                .has_depth_stencil = sp_has_ds,
                .sample_count = sp_samples,
                .attachment_layouts = std::move(sp_att_layouts),
            });
        }

        std::vector<vk_wire::WireSubpassDependency> wire_deps;
        if (!reader.read_array(wire_deps, kMaxRenderPassDependencies) || !reader.at_end()) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }
        std::vector<VkSubpassDependency> deps;
        std::vector<VulkanResourceTable::SubpassDepCompatSig> dep_compat;
        deps.reserve(wire_deps.size());
        dep_compat.reserve(wire_deps.size());
        for (const auto& wd : wire_deps) {
            if (!validate_rp_subpass_dependency(
                    wd.src_subpass,
                    wd.dst_subpass,
                    wd.src_stage_mask,
                    wd.dst_stage_mask,
                    wd.src_access_mask,
                    wd.dst_access_mask,
                    wd.dependency_flags,
                    subpass_count,
                    svc.host_caps.feature_bits)) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
            if ((wd.dependency_flags & VK_DEPENDENCY_VIEW_LOCAL_BIT) != 0u) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
            VkSubpassDependency d{};
            d.srcSubpass = wd.src_subpass;
            d.dstSubpass = wd.dst_subpass;
            d.srcStageMask = static_cast<VkPipelineStageFlags>(wd.src_stage_mask);
            d.dstStageMask = static_cast<VkPipelineStageFlags>(wd.dst_stage_mask);
            d.srcAccessMask = static_cast<VkAccessFlags>(wd.src_access_mask);
            d.dstAccessMask = static_cast<VkAccessFlags>(wd.dst_access_mask);
            d.dependencyFlags = static_cast<VkDependencyFlags>(wd.dependency_flags);
            deps.push_back(d);
            dep_compat.push_back(VulkanResourceTable::SubpassDepCompatSig{
                .src_subpass = wd.src_subpass,
                .dst_subpass = wd.dst_subpass,
                .src_stage_mask = wd.src_stage_mask,
                .dst_stage_mask = wd.dst_stage_mask,
                .src_access_mask = wd.src_access_mask,
                .dst_access_mask = wd.dst_access_mask,
                .dependency_flags = wd.dependency_flags,
                .view_offset = 0,
            });
        }

        VkRenderPassCreateInfo ci{};
        ci.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
        ci.flags = static_cast<VkRenderPassCreateFlags>(flags);
        ci.attachmentCount = static_cast<uint32_t>(atts.size());
        ci.pAttachments = atts.empty() ? nullptr : atts.data();
        ci.subpassCount = static_cast<uint32_t>(subpasses.size());
        ci.pSubpasses = subpasses.data();
        ci.dependencyCount = static_cast<uint32_t>(deps.size());
        ci.pDependencies = deps.empty() ? nullptr : deps.data();

        VkRenderPass rp = VK_NULL_HANDLE;
        const VkResult res = svc.vk->vkCreateRenderPass(svc.device, &ci, nullptr, &rp);
        if (res != VK_SUCCESS || rp == VK_NULL_HANDLE) {
            return make_reply((res != VK_SUCCESS) ? res : VK_ERROR_OUT_OF_DEVICE_MEMORY, serial);
        }
        auto compat_sig = std::make_shared<VulkanResourceTable::RenderPassCompatSig>(
            VulkanResourceTable::RenderPassCompatSig{
                .flags = flags,
                .attachment_formats = att_formats,
                .attachment_samples = att_samples,
                .attachment_flags = std::move(att_flags),
                .subpasses = std::move(subpass_compat),
                .dependencies = std::move(dep_compat),
                .correlated_view_masks = {},
            });
        const uint64_t id = table.add_render_pass(allocation, VulkanResourceTable::RenderPassEntry{
            .handle = rp,
            .attachment_final_layouts = std::move(final_layouts),
            .attachment_initial_layouts = std::move(init_layouts),
            .attachment_formats = std::move(att_formats),
            .attachment_samples = std::move(att_samples),
            .attachment_required_usage = std::move(att_required_usage),
            .subpasses = std::move(subpass_metas),
            .compat_sig = std::move(compat_sig),
            .min_clear_value_count = min_clear_values,
            .subpass_count = static_cast<uint32_t>(subpasses.size()),
        });
        VkWireWriter rw;
        (void)rw.write_pod(id);
        return rw.finish_reply(VK_SUCCESS, serial);
    }

    std::vector<uint8_t> handle_create_render_pass2(VkWireReader& reader, uint64_t serial) {
        const auto& svc = table.services();
        auto create_rp2 = (svc.vk->vkCreateRenderPass2 != nullptr)
                              ? svc.vk->vkCreateRenderPass2
                              : svc.vk->vkCreateRenderPass2KHR;
        if (create_rp2 == nullptr) {
            return make_reply(VK_ERROR_EXTENSION_NOT_PRESENT, serial);
        }
        const bool separate_ds_enabled =
            (svc.host_caps.vk12_feature_bits & kVk12FeatSeparateDepthStencilLayouts) != 0ULL;
        uint32_t flags = 0u;
        std::vector<vk_wire::WireAttachmentDescription2> wire_atts;
        uint32_t subpass_count = 0u;
        if (!reader.read_pod(flags) || flags != 0u ||
            !reader.read_array(wire_atts, kMaxRenderPassAttachments) ||
            !reader.read_pod(subpass_count) ||
            subpass_count == 0u || subpass_count > kMaxRenderPassSubpasses) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }
        if (!table.can_allocate_render_pass()) {
            return make_reply(VK_ERROR_OUT_OF_DEVICE_MEMORY, serial);
        }
        VulkanHandleReservation allocation(table.live_counters(), 1u);
        if (!allocation) {
            return make_reply(VK_ERROR_OUT_OF_DEVICE_MEMORY, serial);
        }

        std::vector<VkAttachmentDescription2> atts;
        std::deque<VkAttachmentDescriptionStencilLayout> att_stencil_arena;
        std::vector<uint32_t> init_layouts;
        std::vector<uint32_t> final_layouts;
        std::vector<uint32_t> init_stencil_layouts;
        std::vector<uint32_t> final_stencil_layouts;
        std::vector<uint32_t> att_formats;
        std::vector<uint32_t> att_samples;
        std::vector<uint32_t> att_flags;
        uint32_t min_clear_values = 0u;
        atts.reserve(wire_atts.size());
        init_layouts.reserve(wire_atts.size());
        final_layouts.reserve(wire_atts.size());
        init_stencil_layouts.reserve(wire_atts.size());
        final_stencil_layouts.reserve(wire_atts.size());
        att_formats.reserve(wire_atts.size());
        att_samples.reserve(wire_atts.size());
        att_flags.reserve(wire_atts.size());
        for (size_t att_idx = 0u; att_idx < wire_atts.size(); ++att_idx) {
            const auto& wa = wire_atts[att_idx];
            const uint32_t clean_init = sanitize_guest_image_layout(wa.initial_layout);
            const uint32_t clean_final = sanitize_guest_image_layout(wa.final_layout);
            if (wa.has_stencil_layout != 0u && !separate_ds_enabled) {
                return make_reply(VK_ERROR_FEATURE_NOT_PRESENT, serial);
            }
            if (!validate_rp_attachment_common(
                    wa.flags, wa.format, wa.samples, wa.load_op, wa.store_op,
                    wa.stencil_load_op, wa.stencil_store_op, clean_init, clean_final,
                    separate_ds_enabled, wa.has_stencil_layout != 0u)) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
            const bool is_stencil_only = is_stencil_only_format(wa.format);
            const bool has_stencil = is_stencil_only || is_depth_stencil_combined_format(wa.format);
            if ((!is_stencil_only && wa.load_op == VK_ATTACHMENT_LOAD_OP_CLEAR) ||
                (has_stencil && wa.stencil_load_op == VK_ATTACHMENT_LOAD_OP_CLEAR)) {
                min_clear_values = static_cast<uint32_t>(att_idx + 1u);
            }
            if (svc.physical_device != VK_NULL_HANDLE &&
                clean_init == VK_IMAGE_LAYOUT_UNDEFINED) {
                // Reject UNDEFINED initialLayout whenever stencilLoadOp == LOAD on any stencil-bearing
                // format, even if VkAttachmentDescriptionStencilLayout is present: Khronos VVL (through
                // 1.4.341.0) raises VUID-VkAttachmentDescription2-pNext-06704 on UNDEFINED + stencil LOAD
                // regardless of pNext, and host drivers may share that assumption (Oracle Finding #28).
                if ((!is_stencil_only && wa.load_op == VK_ATTACHMENT_LOAD_OP_LOAD) ||
                    (has_stencil && wa.stencil_load_op == VK_ATTACHMENT_LOAD_OP_LOAD)) {
                    return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                }
            }
            VkAttachmentDescription2 a{};
            a.sType = VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_2;
            a.flags = static_cast<VkAttachmentDescriptionFlags>(wa.flags);
            a.format = static_cast<VkFormat>(wa.format);
            a.samples = static_cast<VkSampleCountFlagBits>(wa.samples);
            a.loadOp = static_cast<VkAttachmentLoadOp>(wa.load_op);
            a.storeOp = static_cast<VkAttachmentStoreOp>(wa.store_op);
            a.stencilLoadOp = static_cast<VkAttachmentLoadOp>(wa.stencil_load_op);
            a.stencilStoreOp = static_cast<VkAttachmentStoreOp>(wa.stencil_store_op);
            a.initialLayout = static_cast<VkImageLayout>(clean_init);
            a.finalLayout = static_cast<VkImageLayout>(clean_final);
            uint32_t clean_s_init_out = UINT32_MAX;
            uint32_t clean_s_final_out = UINT32_MAX;
            if (wa.has_stencil_layout != 0u) {
                const uint32_t clean_s_init = sanitize_guest_image_layout(wa.stencil_initial_layout);
                const uint32_t clean_s_final = sanitize_guest_image_layout(wa.stencil_final_layout);
                if (!is_valid_stencil_only_layout(clean_s_init, true) ||
                    !is_valid_stencil_only_layout(clean_s_final, false) ||
                    (wa.stencil_load_op == VK_ATTACHMENT_LOAD_OP_LOAD &&
                     clean_s_init == VK_IMAGE_LAYOUT_UNDEFINED)) {
                    return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                }
                clean_s_init_out = clean_s_init;
                clean_s_final_out = clean_s_final;
                auto& sl = att_stencil_arena.emplace_back();
                sl.sType = VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_STENCIL_LAYOUT;
                sl.stencilInitialLayout = static_cast<VkImageLayout>(clean_s_init);
                sl.stencilFinalLayout = static_cast<VkImageLayout>(clean_s_final);
                a.pNext = &sl;
            }
            atts.push_back(a);
            init_layouts.push_back(clean_init);
            final_layouts.push_back(clean_final);
            init_stencil_layouts.push_back(clean_s_init_out);
            final_stencil_layouts.push_back(clean_s_final_out);
            att_formats.push_back(wa.format);
            att_samples.push_back(wa.samples);
            att_flags.push_back(wa.flags);
        }

        std::deque<std::vector<VkAttachmentReference2>> ref_arena;
        std::deque<VkAttachmentReference2> ds_arena;
        std::deque<VkAttachmentReferenceStencilLayout> ref_stencil_arena;
        std::deque<VkSubpassDescriptionDepthStencilResolve> ds_resolve_arena;
        std::deque<std::vector<uint32_t>> preserve_arena;
        std::vector<VkSubpassDescription2> subpasses;
        std::vector<VulkanResourceTable::RenderPassSubpassMeta> subpass_metas;
        std::vector<VulkanResourceTable::SubpassCompatSig> subpass_compat;
        subpasses.reserve(subpass_count);
        subpass_metas.reserve(subpass_count);
        subpass_compat.reserve(subpass_count);

        auto pack_single_ref2 = [&](const vk_wire::WireAttachmentRef2& r,
                                    VkAttachmentReference2& dst,
                                    bool is_color,
                                    bool is_ds,
                                    bool is_input,
                                    VkResult& out_err) -> bool {
            dst = VkAttachmentReference2{};
            dst.sType = VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2;
            dst.attachment = r.attachment;
            const uint32_t clean = sanitize_guest_image_layout(r.layout);
            dst.layout = static_cast<VkImageLayout>(clean);
            dst.aspectMask = static_cast<VkImageAspectFlags>(r.aspect_mask);
            constexpr uint32_t kAllowedCoreAspects =
                VK_IMAGE_ASPECT_COLOR_BIT | VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
            const bool clean_depth_sep = (clean == VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL ||
                                          clean == VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL);
            const bool clean_stencil_sep = (clean == VK_IMAGE_LAYOUT_STENCIL_ATTACHMENT_OPTIMAL ||
                                            clean == VK_IMAGE_LAYOUT_STENCIL_READ_ONLY_OPTIMAL);
            if (!is_valid_rp_image_layout(clean, r.attachment == VK_ATTACHMENT_UNUSED) ||
                (r.aspect_mask & ~kAllowedCoreAspects) != 0u ||
                (!separate_ds_enabled && (clean_depth_sep || clean_stencil_sep))) {
                out_err = VK_ERROR_INITIALIZATION_FAILED;
                return false;
            }
            if (r.attachment != VK_ATTACHMENT_UNUSED) {
                if (r.attachment >= wire_atts.size()) {
                    out_err = VK_ERROR_INITIALIZATION_FAILED;
                    return false;
                }
                const uint32_t fmt = wire_atts[r.attachment].format;
                const bool att_is_ds = is_depth_or_stencil_format(fmt);
                const bool att_combined = is_depth_stencil_combined_format(fmt);
                const bool att_stencil_only = is_stencil_only_format(fmt);
                const bool att_depth_only = att_is_ds && !att_combined && !att_stencil_only;
                if (!att_is_ds && (clean_depth_sep || clean_stencil_sep ||
                                   clean == VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL ||
                                   clean == VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL ||
                                   clean == VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL ||
                                   clean == VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_STENCIL_READ_ONLY_OPTIMAL)) {
                    out_err = VK_ERROR_INITIALIZATION_FAILED;
                    return false;
                }
                if (att_combined && (clean_stencil_sep || (r.has_stencil_layout == 0u && clean_depth_sep))) {
                    out_err = VK_ERROR_INITIALIZATION_FAILED;
                    return false;
                }
                if (att_depth_only && clean_stencil_sep) {
                    out_err = VK_ERROR_INITIALIZATION_FAILED;
                    return false;
                }
                if (att_stencil_only && clean_depth_sep) {
                    out_err = VK_ERROR_INITIALIZATION_FAILED;
                    return false;
                }
                if (is_color) {
                    bool fmt_ok = true;
                    if (svc.physical_device != VK_NULL_HANDLE &&
                        svc.vk->vkGetPhysicalDeviceFormatProperties != nullptr) {
                        VkFormatProperties fp{};
                        svc.vk->vkGetPhysicalDeviceFormatProperties(
                            svc.physical_device, static_cast<VkFormat>(fmt), &fp);
                        fmt_ok = ((fp.optimalTilingFeatures | fp.linearTilingFeatures) &
                                  VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) != 0u;
                    }
                    if (att_is_ds || !fmt_ok ||
                        (clean != VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL &&
                         clean != VK_IMAGE_LAYOUT_GENERAL &&
                         clean != VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL)) {
                        out_err = VK_ERROR_INITIALIZATION_FAILED;
                        return false;
                    }
                }
                if (is_ds) {
                    bool fmt_ok = true;
                    if (svc.physical_device != VK_NULL_HANDLE &&
                        svc.vk->vkGetPhysicalDeviceFormatProperties != nullptr) {
                        VkFormatProperties fp{};
                        svc.vk->vkGetPhysicalDeviceFormatProperties(
                            svc.physical_device, static_cast<VkFormat>(fmt), &fp);
                        fmt_ok = ((fp.optimalTilingFeatures | fp.linearTilingFeatures) &
                                  VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) != 0u;
                    }
                    if (!att_is_ds || !fmt_ok ||
                        clean == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL ||
                        clean == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL ||
                        clean == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL ||
                        clean == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL) {
                        out_err = VK_ERROR_INITIALIZATION_FAILED;
                        return false;
                    }
                }
                if (is_input &&
                    (r.aspect_mask == 0u ||
                     clean == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL ||
                     clean == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL ||
                     (att_is_ds && clean == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL))) {
                    out_err = VK_ERROR_INITIALIZATION_FAILED;
                    return false;
                }
            }
            if (r.has_stencil_layout != 0u) {
                if (!separate_ds_enabled) {
                    out_err = VK_ERROR_FEATURE_NOT_PRESENT;
                    return false;
                }
                const uint32_t clean_sl = sanitize_guest_image_layout(r.stencil_layout);
                if (!is_valid_stencil_only_layout(clean_sl, false) ||
                    (r.attachment != VK_ATTACHMENT_UNUSED &&
                     !(is_stencil_only_format(wire_atts[r.attachment].format) ||
                       is_depth_stencil_combined_format(wire_atts[r.attachment].format)))) {
                    out_err = VK_ERROR_INITIALIZATION_FAILED;
                    return false;
                }
                auto& sl = ref_stencil_arena.emplace_back();
                sl.sType = VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_STENCIL_LAYOUT;
                sl.stencilLayout = static_cast<VkImageLayout>(clean_sl);
                dst.pNext = &sl;
            }
            return true;
        };

        auto to_refs2 = [&](const std::vector<vk_wire::WireAttachmentRef2>& src,
                            std::vector<VkAttachmentReference2>& dst,
                            bool is_color,
                            bool is_input,
                            VkResult& out_err) -> bool {
            dst.clear();
            dst.reserve(src.size());
            for (const auto& r : src) {
                VkAttachmentReference2 ref{};
                if (!pack_single_ref2(r, ref, is_color, false, is_input, out_err)) {
                    return false;
                }
                dst.push_back(ref);
            }
            return true;
        };

        bool any_multiview = false;
        bool any_non_multiview = false;
        std::vector<uint32_t> att_required_usage(wire_atts.size(), 0u);
        std::vector<bool> att_seen(wire_atts.size(), false);
        for (uint32_t i = 0u; i < subpass_count; ++i) {
            uint32_t sp_flags = 0u;
            uint32_t bind_point = 0u;
            uint32_t view_mask = 0u;
            std::vector<vk_wire::WireAttachmentRef2> w_inputs;
            std::vector<vk_wire::WireAttachmentRef2> w_colors;
            std::vector<vk_wire::WireAttachmentRef2> w_resolves;
            uint32_t has_ds = 0u;
            vk_wire::WireAttachmentRef2 w_ds{};
            uint32_t has_ds_resolve = 0u;
            uint32_t depth_resolve_mode = 0u;
            uint32_t stencil_resolve_mode = 0u;
            vk_wire::WireAttachmentRef2 w_ds_resolve{};
            std::vector<uint32_t> preserve;
            if (!reader.read_pod(sp_flags) || sp_flags != 0u ||
                !reader.read_pod(bind_point) ||
                bind_point != static_cast<uint32_t>(VK_PIPELINE_BIND_POINT_GRAPHICS) ||
                !reader.read_pod(view_mask) ||
                !reader.read_array(w_inputs, kMaxRenderPassAttachments) ||
                !reader.read_array(w_colors, kMaxRenderPassAttachments) ||
                !reader.read_array(w_resolves, kMaxRenderPassAttachments) ||
                !reader.read_pod(has_ds) || !reader.read_pod(w_ds) ||
                !reader.read_pod(has_ds_resolve) || !reader.read_pod(depth_resolve_mode) ||
                !reader.read_pod(stencil_resolve_mode) || !reader.read_pod(w_ds_resolve) ||
                !reader.read_array(preserve, kMaxRenderPassAttachments)) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
            if (view_mask != 0u) {
                if ((svc.host_caps.vk11_feature_bits & kVk11FeatMultiview) == 0ULL ||
                    (view_mask >> 6u) != 0u) {
                    return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                }
                any_multiview = true;
            } else {
                any_non_multiview = true;
            }
            if (!w_resolves.empty() && w_resolves.size() != w_colors.size()) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
            if (svc.has_device_limits && w_colors.size() > svc.device_limits.maxColorAttachments) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }

            VkResult ref_err = VK_SUCCESS;
            auto& inputs = ref_arena.emplace_back();
            auto& colors = ref_arena.emplace_back();
            auto& resolves = ref_arena.emplace_back();
            if (!to_refs2(w_inputs, inputs, false, true, ref_err) ||
                !to_refs2(w_colors, colors, true, false, ref_err) ||
                !to_refs2(w_resolves, resolves, true, false, ref_err)) {
                return make_reply(ref_err, serial);
            }
            uint32_t sp_samples = 0u;
            for (const auto& cref : colors) {
                if (cref.attachment != VK_ATTACHMENT_UNUSED) {
                    const uint32_t s = wire_atts[cref.attachment].samples;
                    if (sp_samples == 0u) {
                        sp_samples = s;
                    } else if (sp_samples != s) {
                        return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                    }
                }
            }
            for (size_t k = 0u; k < resolves.size(); ++k) {
                if (resolves[k].attachment != VK_ATTACHMENT_UNUSED) {
                    if (colors[k].attachment == VK_ATTACHMENT_UNUSED ||
                        wire_atts[colors[k].attachment].samples <= VK_SAMPLE_COUNT_1_BIT ||
                        wire_atts[resolves[k].attachment].samples != VK_SAMPLE_COUNT_1_BIT ||
                        wire_atts[colors[k].attachment].format != wire_atts[resolves[k].attachment].format) {
                        return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                    }
                }
            }
            if (has_ds != 0u && w_ds.attachment != VK_ATTACHMENT_UNUSED &&
                w_ds.attachment >= wire_atts.size()) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
            if (has_ds_resolve != 0u && w_ds_resolve.attachment != VK_ATTACHMENT_UNUSED &&
                w_ds_resolve.attachment >= wire_atts.size()) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
            std::unordered_set<uint32_t> sp_used_atts;
            std::vector<VulkanResourceTable::SubpassAttachmentLayout> sp_att_layouts;
            auto first_use_clear_ok2 = [&](const vk_wire::WireAttachmentRef2& wr) noexcept -> bool {
                if (wr.attachment == VK_ATTACHMENT_UNUSED || wr.attachment >= wire_atts.size() ||
                    att_seen[wr.attachment]) {
                    return true;
                }
                const auto& wa = wire_atts[wr.attachment];
                const uint32_t clean = sanitize_guest_image_layout(wr.layout);
                const bool is_ro =
                    clean == static_cast<uint32_t>(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) ||
                    clean == static_cast<uint32_t>(VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL) ||
                    clean == static_cast<uint32_t>(VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL) ||
                    clean == static_cast<uint32_t>(VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL) ||
                    clean == static_cast<uint32_t>(VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL);
                if (wa.load_op == static_cast<uint32_t>(VK_ATTACHMENT_LOAD_OP_CLEAR) && is_ro) {
                    return false;
                }
                if (wa.stencil_load_op == static_cast<uint32_t>(VK_ATTACHMENT_LOAD_OP_CLEAR)) {
                    auto is_s_ro = [](uint32_t l) noexcept {
                        return l == static_cast<uint32_t>(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) ||
                               l == static_cast<uint32_t>(VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL) ||
                               l == static_cast<uint32_t>(VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_STENCIL_READ_ONLY_OPTIMAL) ||
                               l == static_cast<uint32_t>(VK_IMAGE_LAYOUT_STENCIL_READ_ONLY_OPTIMAL) ||
                               l == static_cast<uint32_t>(VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL);
                    };
                    if (is_s_ro(clean) ||
                        (wr.has_stencil_layout != 0u && is_s_ro(sanitize_guest_image_layout(wr.stencil_layout)))) {
                        return false;
                    }
                }
                return true;
            };
            auto push_sp_layout2 = [&](const vk_wire::WireAttachmentRef2& wr) {
                sp_att_layouts.push_back(VulkanResourceTable::SubpassAttachmentLayout{
                    .attachment = wr.attachment,
                    .layout = sanitize_guest_image_layout(wr.layout),
                    .has_stencil_layout = (wr.has_stencil_layout != 0u),
                    .stencil_layout = (wr.has_stencil_layout != 0u)
                                          ? sanitize_guest_image_layout(wr.stencil_layout)
                                          : 0u,
                });
            };
            for (const auto& wr : w_inputs) {
                if (wr.attachment != VK_ATTACHMENT_UNUSED && wr.attachment < att_required_usage.size()) {
                    if (!first_use_clear_ok2(wr)) {
                        return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                    }
                    sp_used_atts.insert(wr.attachment);
                    att_required_usage[wr.attachment] |= VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT;
                    push_sp_layout2(wr);
                }
            }
            for (const auto& wr : w_colors) {
                if (wr.attachment != VK_ATTACHMENT_UNUSED && wr.attachment < att_required_usage.size()) {
                    if (!first_use_clear_ok2(wr)) {
                        return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                    }
                    sp_used_atts.insert(wr.attachment);
                    att_required_usage[wr.attachment] |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
                    push_sp_layout2(wr);
                }
            }
            for (const auto& wr : w_resolves) {
                if (wr.attachment != VK_ATTACHMENT_UNUSED && wr.attachment < att_required_usage.size()) {
                    if (!first_use_clear_ok2(wr)) {
                        return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                    }
                    sp_used_atts.insert(wr.attachment);
                    att_required_usage[wr.attachment] |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
                    push_sp_layout2(wr);
                }
            }
            if (has_ds != 0u && w_ds.attachment != VK_ATTACHMENT_UNUSED &&
                w_ds.attachment < att_required_usage.size()) {
                if (!first_use_clear_ok2(w_ds)) {
                    return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                }
                sp_used_atts.insert(w_ds.attachment);
                att_required_usage[w_ds.attachment] |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
                push_sp_layout2(w_ds);
            }
            if (has_ds_resolve != 0u && w_ds_resolve.attachment != VK_ATTACHMENT_UNUSED &&
                w_ds_resolve.attachment < att_required_usage.size()) {
                if (!first_use_clear_ok2(w_ds_resolve)) {
                    return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                }
                sp_used_atts.insert(w_ds_resolve.attachment);
                att_required_usage[w_ds_resolve.attachment] |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
                push_sp_layout2(w_ds_resolve);
            }
            for (uint32_t a : sp_used_atts) {
                if (a < att_seen.size()) {
                    att_seen[a] = true;
                }
            }
            std::unordered_set<uint32_t> seen_pres;
            for (uint32_t p_att : preserve) {
                if (p_att >= wire_atts.size() || sp_used_atts.contains(p_att) || !seen_pres.insert(p_att).second) {
                    return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                }
            }
            auto& pres = preserve_arena.emplace_back(std::move(preserve));

            VkSubpassDescription2 sp{};
            sp.sType = VK_STRUCTURE_TYPE_SUBPASS_DESCRIPTION_2;
            sp.flags = static_cast<VkSubpassDescriptionFlags>(sp_flags);
            sp.pipelineBindPoint = static_cast<VkPipelineBindPoint>(bind_point);
            sp.viewMask = view_mask;
            sp.inputAttachmentCount = static_cast<uint32_t>(inputs.size());
            sp.pInputAttachments = inputs.empty() ? nullptr : inputs.data();
            sp.colorAttachmentCount = static_cast<uint32_t>(colors.size());
            sp.pColorAttachments = colors.empty() ? nullptr : colors.data();
            sp.pResolveAttachments = resolves.empty() ? nullptr : resolves.data();
            if (has_ds != 0u) {
                auto& ds_ref = ds_arena.emplace_back();
                if (!pack_single_ref2(w_ds, ds_ref, false, true, false, ref_err)) {
                    return make_reply(ref_err, serial);
                }
                sp.pDepthStencilAttachment = &ds_ref;
            }
            if (has_ds_resolve != 0u) {
                uint32_t sup_depth_modes = 0u;
                uint32_t sup_stencil_modes = 0u;
                bool indep_resolve_none = false;
                bool indep_resolve = false;
                decode_ds_resolve_caps(
                    svc.host_caps.caps_reserved0,
                    sup_depth_modes,
                    sup_stencil_modes,
                    indep_resolve_none,
                    indep_resolve);
                auto valid_rmode = [](uint32_t m, uint32_t supported_mask) noexcept {
                    return m == VK_RESOLVE_MODE_NONE ||
                           (std::has_single_bit(m) && (m & supported_mask) == m);
                };
                if (has_ds == 0u || w_ds.attachment == VK_ATTACHMENT_UNUSED ||
                    !valid_rmode(depth_resolve_mode, sup_depth_modes) ||
                    !valid_rmode(stencil_resolve_mode, sup_stencil_modes) ||
                    (depth_resolve_mode == VK_RESOLVE_MODE_NONE &&
                     stencil_resolve_mode == VK_RESOLVE_MODE_NONE)) {
                    return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                }
                const uint32_t ds_fmt = wire_atts[w_ds.attachment].format;
                const bool ds_has_stencil =
                    is_stencil_only_format(ds_fmt) || is_depth_stencil_combined_format(ds_fmt);
                const bool ds_has_depth = !is_stencil_only_format(ds_fmt);
                if ((!ds_has_depth && depth_resolve_mode != VK_RESOLVE_MODE_NONE) ||
                    (!ds_has_stencil && stencil_resolve_mode != VK_RESOLVE_MODE_NONE)) {
                    return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                }
                if (ds_has_depth && ds_has_stencil) {
                    const bool d_none = (depth_resolve_mode == VK_RESOLVE_MODE_NONE);
                    const bool s_none = (stencil_resolve_mode == VK_RESOLVE_MODE_NONE);
                    if (!indep_resolve_none && (d_none != s_none)) {
                        return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                    }
                    if (!indep_resolve && !d_none && !s_none &&
                        depth_resolve_mode != stencil_resolve_mode) {
                        return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                    }
                }
                auto& ds_res_ref = ds_arena.emplace_back();
                if (!pack_single_ref2(w_ds_resolve, ds_res_ref, false, true, false, ref_err)) {
                    return make_reply(ref_err, serial);
                }
                if (w_ds_resolve.attachment != VK_ATTACHMENT_UNUSED &&
                    (wire_atts[w_ds.attachment].samples <= VK_SAMPLE_COUNT_1_BIT ||
                     wire_atts[w_ds_resolve.attachment].samples != VK_SAMPLE_COUNT_1_BIT ||
                     wire_atts[w_ds.attachment].format != wire_atts[w_ds_resolve.attachment].format)) {
                    return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                }

                auto& ds_res = ds_resolve_arena.emplace_back();
                ds_res.sType = VK_STRUCTURE_TYPE_SUBPASS_DESCRIPTION_DEPTH_STENCIL_RESOLVE;
                ds_res.depthResolveMode = static_cast<VkResolveModeFlagBits>(depth_resolve_mode);
                ds_res.stencilResolveMode = static_cast<VkResolveModeFlagBits>(stencil_resolve_mode);
                ds_res.pDepthStencilResolveAttachment = &ds_res_ref;
                sp.pNext = &ds_res;
            }
            const bool sp_has_ds = (has_ds != 0u && w_ds.attachment != VK_ATTACHMENT_UNUSED);
            if (sp_has_ds) {
                const uint32_t s = wire_atts[w_ds.attachment].samples;
                if (sp_samples == 0u) {
                    sp_samples = s;
                } else if (sp_samples != s) {
                    return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                }
            }
            sp.preserveAttachmentCount = static_cast<uint32_t>(pres.size());
            sp.pPreserveAttachments = pres.empty() ? nullptr : pres.data();
            subpasses.push_back(sp);
            VulkanResourceTable::SubpassCompatSig sc{};
            sc.flags = sp_flags;
            sc.view_mask = view_mask;
            sc.inputs.reserve(inputs.size());
            for (const auto& r : inputs) sc.inputs.push_back(r.attachment);
            sc.colors.reserve(colors.size());
            for (const auto& r : colors) sc.colors.push_back(r.attachment);
            sc.resolves.reserve(resolves.size());
            for (const auto& r : resolves) sc.resolves.push_back(r.attachment);
            if (std::all_of(sc.resolves.begin(), sc.resolves.end(),
                            [](uint32_t idx) noexcept { return idx == VK_ATTACHMENT_UNUSED; })) {
                sc.resolves.clear();
            }
            sc.depth_stencil = sp_has_ds ? w_ds.attachment : VK_ATTACHMENT_UNUSED;
            sc.depth_stencil_resolve =
                (has_ds_resolve != 0u) ? w_ds_resolve.attachment : VK_ATTACHMENT_UNUSED;
            sc.depth_resolve_mode = (has_ds_resolve != 0u) ? depth_resolve_mode : 0u;
            sc.stencil_resolve_mode = (has_ds_resolve != 0u) ? stencil_resolve_mode : 0u;
            sc.preserve = pres;
            subpass_compat.push_back(std::move(sc));
            subpass_metas.push_back(VulkanResourceTable::RenderPassSubpassMeta{
                .color_attachment_count = static_cast<uint32_t>(colors.size()),
                .has_depth_stencil = sp_has_ds,
                .sample_count = sp_samples,
                .attachment_layouts = std::move(sp_att_layouts),
            });
        }
        if (any_multiview && any_non_multiview) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }

        std::vector<vk_wire::WireSubpassDependency2> wire_deps;
        std::vector<uint32_t> correlated_view_masks;
        if (!reader.read_array(wire_deps, kMaxRenderPassDependencies) ||
            !reader.read_array(correlated_view_masks, 64u) || !reader.at_end()) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }
        if (!correlated_view_masks.empty() && !any_multiview) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }
        std::vector<VkSubpassDependency2> deps;
        std::vector<VulkanResourceTable::SubpassDepCompatSig> dep_compat;
        deps.reserve(wire_deps.size());
        dep_compat.reserve(wire_deps.size());
        for (const auto& wd : wire_deps) {
            if (!validate_rp_subpass_dependency(
                    wd.src_subpass,
                    wd.dst_subpass,
                    wd.src_stage_mask,
                    wd.dst_stage_mask,
                    wd.src_access_mask,
                    wd.dst_access_mask,
                    wd.dependency_flags,
                    subpass_count,
                    svc.host_caps.feature_bits)) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
            if (wd.view_offset != 0 && (wd.dependency_flags & VK_DEPENDENCY_VIEW_LOCAL_BIT) == 0u) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
            if (!any_multiview && (wd.dependency_flags & VK_DEPENDENCY_VIEW_LOCAL_BIT) != 0u) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
            VkSubpassDependency2 d{};
            d.sType = VK_STRUCTURE_TYPE_SUBPASS_DEPENDENCY_2;
            d.srcSubpass = wd.src_subpass;
            d.dstSubpass = wd.dst_subpass;
            d.srcStageMask = static_cast<VkPipelineStageFlags>(wd.src_stage_mask);
            d.dstStageMask = static_cast<VkPipelineStageFlags>(wd.dst_stage_mask);
            d.srcAccessMask = static_cast<VkAccessFlags>(wd.src_access_mask);
            d.dstAccessMask = static_cast<VkAccessFlags>(wd.dst_access_mask);
            d.dependencyFlags = static_cast<VkDependencyFlags>(wd.dependency_flags);
            d.viewOffset = wd.view_offset;
            deps.push_back(d);
            dep_compat.push_back(VulkanResourceTable::SubpassDepCompatSig{
                .src_subpass = wd.src_subpass,
                .dst_subpass = wd.dst_subpass,
                .src_stage_mask = wd.src_stage_mask,
                .dst_stage_mask = wd.dst_stage_mask,
                .src_access_mask = wd.src_access_mask,
                .dst_access_mask = wd.dst_access_mask,
                .dependency_flags = wd.dependency_flags,
                .view_offset = wd.view_offset,
            });
        }

        VkRenderPassCreateInfo2 ci{};
        ci.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO_2;
        ci.flags = static_cast<VkRenderPassCreateFlags>(flags);
        ci.attachmentCount = static_cast<uint32_t>(atts.size());
        ci.pAttachments = atts.empty() ? nullptr : atts.data();
        ci.subpassCount = static_cast<uint32_t>(subpasses.size());
        ci.pSubpasses = subpasses.data();
        ci.dependencyCount = static_cast<uint32_t>(deps.size());
        ci.pDependencies = deps.empty() ? nullptr : deps.data();
        ci.correlatedViewMaskCount = static_cast<uint32_t>(correlated_view_masks.size());
        ci.pCorrelatedViewMasks = correlated_view_masks.empty() ? nullptr : correlated_view_masks.data();

        VkRenderPass rp = VK_NULL_HANDLE;
        const VkResult res = create_rp2(svc.device, &ci, nullptr, &rp);
        if (res != VK_SUCCESS || rp == VK_NULL_HANDLE) {
            return make_reply((res != VK_SUCCESS) ? res : VK_ERROR_OUT_OF_DEVICE_MEMORY, serial);
        }
        auto compat_sig = std::make_shared<VulkanResourceTable::RenderPassCompatSig>(
            VulkanResourceTable::RenderPassCompatSig{
                .flags = flags,
                .attachment_formats = att_formats,
                .attachment_samples = att_samples,
                .attachment_flags = std::move(att_flags),
                .subpasses = std::move(subpass_compat),
                .dependencies = std::move(dep_compat),
                .correlated_view_masks = std::move(correlated_view_masks),
            });
        const uint64_t id = table.add_render_pass(allocation, VulkanResourceTable::RenderPassEntry{
            .handle = rp,
            .attachment_final_layouts = std::move(final_layouts),
            .attachment_initial_layouts = std::move(init_layouts),
            .attachment_final_stencil_layouts = std::move(final_stencil_layouts),
            .attachment_initial_stencil_layouts = std::move(init_stencil_layouts),
            .attachment_formats = std::move(att_formats),
            .attachment_samples = std::move(att_samples),
            .attachment_required_usage = std::move(att_required_usage),
            .subpasses = std::move(subpass_metas),
            .compat_sig = std::move(compat_sig),
            .min_clear_value_count = min_clear_values,
            .subpass_count = static_cast<uint32_t>(subpasses.size()),
        });
        VkWireWriter rw;
        (void)rw.write_pod(id);
        return rw.finish_reply(VK_SUCCESS, serial);
    }

    std::vector<uint8_t> handle_create_framebuffer(VkWireReader& reader, uint64_t serial) {
        uint32_t flags = 0u;
        uint64_t rp_id = 0ULL;
        uint32_t width = 0u;
        uint32_t height = 0u;
        uint32_t layers = 0u;
        std::vector<uint64_t> view_ids;
        if (!reader.read_pod(flags) || !reader.read_pod(rp_id) ||
            !reader.read_pod(width) || !reader.read_pod(height) || !reader.read_pod(layers) ||
            !reader.read_array(view_ids, kMaxRenderPassAttachments)) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }
        const auto* rp = table.find_render_pass(rp_id);
        if (rp == nullptr || rp->handle == VK_NULL_HANDLE) {
            return make_reply(VK_ERROR_UNKNOWN, serial);
        }
        const auto& caps = table.services().host_caps;
        if ((flags & ~static_cast<uint32_t>(VK_FRAMEBUFFER_CREATE_IMAGELESS_BIT)) != 0u ||
            width == 0u || height == 0u || layers == 0u ||
            (caps.max_framebuffer_width != 0u && width > caps.max_framebuffer_width) ||
            (caps.max_framebuffer_height != 0u && height > caps.max_framebuffer_height) ||
            (table.services().has_device_limits &&
             layers > table.services().device_limits.maxFramebufferLayers)) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }
        bool rp_has_multiview = false;
        std::vector<uint32_t> att_min_layers(rp->attachment_final_layouts.size(), layers);
        if (rp->compat_sig) {
            for (const auto& sp : rp->compat_sig->subpasses) {
                if (sp.view_mask == 0u) {
                    continue;
                }
                rp_has_multiview = true;
                const uint32_t need_layers = static_cast<uint32_t>(std::bit_width(sp.view_mask));
                auto mark_att = [&](uint32_t idx) noexcept {
                    if (idx < att_min_layers.size() && need_layers > att_min_layers[idx]) {
                        att_min_layers[idx] = need_layers;
                    }
                };
                for (uint32_t idx : sp.inputs) {
                    mark_att(idx);
                }
                for (uint32_t idx : sp.colors) {
                    mark_att(idx);
                }
                for (uint32_t idx : sp.resolves) {
                    mark_att(idx);
                }
                mark_att(sp.depth_stencil);
                mark_att(sp.depth_stencil_resolve);
            }
        }
        if (rp_has_multiview && layers != 1u) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }
        if (!table.can_allocate_framebuffer()) {
            return make_reply(VK_ERROR_OUT_OF_DEVICE_MEMORY, serial);
        }
        VulkanHandleReservation allocation(table.live_counters(), 1u);
        if (!allocation) {
            return make_reply(VK_ERROR_OUT_OF_DEVICE_MEMORY, serial);
        }

        const auto& svc = table.services();
        const bool imageless = (flags & VK_FRAMEBUFFER_CREATE_IMAGELESS_BIT) != 0u;
        std::vector<VkImageView> views;
        std::vector<uint64_t> fb_image_ids;
        std::deque<std::vector<VkFormat>> view_formats_arena;
        std::vector<VkFramebufferAttachmentImageInfo> att_infos;
        std::optional<std::vector<VkExtent2D>> imageless_attachment_extents;
        std::vector<uint32_t> imageless_attachment_usages;
        std::vector<uint32_t> imageless_attachment_flags;
        VkFramebufferAttachmentsCreateInfo fb_atts_ci{};
        fb_atts_ci.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_ATTACHMENTS_CREATE_INFO;

        if (imageless) {
            if (!svc.imageless_framebuffer_enabled) {
                return make_reply(VK_ERROR_FEATURE_NOT_PRESENT, serial);
            }
            uint32_t att_count = 0u;
            if (!reader.read_pod(att_count) || att_count > kMaxRenderPassAttachments) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
            if (!view_ids.empty() || att_count != rp->attachment_final_layouts.size()) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
            imageless_attachment_extents.emplace();
            imageless_attachment_extents->reserve(att_count);
            imageless_attachment_usages.reserve(att_count);
            imageless_attachment_flags.reserve(att_count);
            att_infos.reserve(att_count);
            for (uint32_t i = 0u; i < att_count; ++i) {
                uint32_t att_flags = 0u;
                uint32_t att_usage = 0u;
                uint32_t att_w = 0u;
                uint32_t att_h = 0u;
                uint32_t att_layers = 0u;
                std::vector<uint32_t> fmts_u32;
                if (!reader.read_pod(att_flags) || !reader.read_pod(att_usage) ||
                    !reader.read_pod(att_w) || !reader.read_pod(att_h) ||
                    !reader.read_pod(att_layers) || !reader.read_array(fmts_u32, 64u) ||
                    (att_flags & ~kAllowedImageCreateFlags) != 0u ||
                    att_usage == 0u || (att_usage & ~kAllowedImageUsageBits) != 0u ||
                    (i < rp->attachment_required_usage.size() &&
                     (att_usage & rp->attachment_required_usage[i]) != rp->attachment_required_usage[i]) ||
                    att_w < width || att_h < height ||
                    att_layers < ((i < att_min_layers.size()) ? att_min_layers[i] : layers) ||
                    fmts_u32.empty()) {
                    return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                }
                bool matches_rp_fmt = (i >= rp->attachment_formats.size());
                auto& fmts = view_formats_arena.emplace_back();
                fmts.reserve(fmts_u32.size());
                for (uint32_t f : fmts_u32) {
                    if (!is_valid_core_vk_format(f)) {
                        return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                    }
                    if (i < rp->attachment_formats.size() && f == rp->attachment_formats[i]) {
                        matches_rp_fmt = true;
                    }
                    fmts.push_back(static_cast<VkFormat>(f));
                }
                if (!matches_rp_fmt) {
                    return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                }
                VkFramebufferAttachmentImageInfo ainfo{};
                ainfo.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_ATTACHMENT_IMAGE_INFO;
                ainfo.flags = static_cast<VkImageCreateFlags>(att_flags);
                ainfo.usage = static_cast<VkImageUsageFlags>(att_usage);
                ainfo.width = att_w;
                ainfo.height = att_h;
                ainfo.layerCount = att_layers;
                ainfo.viewFormatCount = static_cast<uint32_t>(fmts.size());
                ainfo.pViewFormats = fmts.empty() ? nullptr : fmts.data();
                att_infos.push_back(ainfo);
                imageless_attachment_extents->push_back({att_w, att_h});
                imageless_attachment_usages.push_back(att_usage);
                imageless_attachment_flags.push_back(att_flags);
            }
            fb_atts_ci.attachmentImageInfoCount = static_cast<uint32_t>(att_infos.size());
            fb_atts_ci.pAttachmentImageInfos = att_infos.empty() ? nullptr : att_infos.data();
        } else {
            if (view_ids.size() != rp->attachment_final_layouts.size()) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
            views.reserve(view_ids.size());
            fb_image_ids.reserve(view_ids.size());
            for (size_t i = 0u; i < view_ids.size(); ++i) {
                const uint64_t vid = view_ids[i];
                const auto* v = table.find_image_view(vid);
                if (v == nullptr || v->handle == VK_NULL_HANDLE) {
                    return make_reply(VK_ERROR_UNKNOWN, serial);
                }
                if (!VulkanResourceTable::is_image_view_usable(v)) {
                    return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                }
                const bool fb_view_type_ok =
                    (v->view_type == static_cast<uint32_t>(VK_IMAGE_VIEW_TYPE_1D) ||
                     v->view_type == static_cast<uint32_t>(VK_IMAGE_VIEW_TYPE_1D_ARRAY) ||
                     v->view_type == static_cast<uint32_t>(VK_IMAGE_VIEW_TYPE_2D) ||
                     v->view_type == static_cast<uint32_t>(VK_IMAGE_VIEW_TYPE_2D_ARRAY));
                if (!fb_view_type_ok ||
                    v->extent.width < width || v->extent.height < height ||
                    v->level_count != 1u ||
                    v->layer_count < ((i < att_min_layers.size()) ? att_min_layers[i] : layers) ||
                    !v->identity_swizzle) {
                    return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                }
                if (i < rp->attachment_formats.size() && v->format != 0u &&
                    v->format != rp->attachment_formats[i]) {
                    return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                }
                const uint32_t req_usage =
                    (i < rp->attachment_required_usage.size()) ? rp->attachment_required_usage[i] : 0u;
                if ((req_usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) != 0u &&
                    (v->aspect_mask & VK_IMAGE_ASPECT_COLOR_BIT) == 0u) {
                    return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                }
                if ((req_usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT) != 0u &&
                    (v->aspect_mask & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) == 0u) {
                    return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                }
                if (const auto* parent_img = table.find_image(v->image_id)) {
                    if (!VulkanResourceTable::is_image_usable(parent_img)) {
                        return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                    }
                    if (i < rp->attachment_samples.size() &&
                        parent_img->samples != rp->attachment_samples[i]) {
                        return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                    }
                    const uint32_t view_eff_usage = (v->usage != 0u) ? v->usage : parent_img->usage;
                    if (req_usage != 0u && (view_eff_usage & req_usage) != req_usage) {
                        return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                    }
                    if (parent_img->image_type == static_cast<uint32_t>(VK_IMAGE_TYPE_3D) &&
                        v->view_type != static_cast<uint32_t>(VK_IMAGE_VIEW_TYPE_2D) &&
                        v->view_type != static_cast<uint32_t>(VK_IMAGE_VIEW_TYPE_2D_ARRAY)) {
                        return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                    }
                }
                views.push_back(v->handle);
                fb_image_ids.push_back(v->image_id);
            }
        }
        if (!reader.at_end()) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }

        VkFramebufferCreateInfo ci{};
        ci.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        ci.pNext = imageless ? &fb_atts_ci : nullptr;
        ci.flags = static_cast<VkFramebufferCreateFlags>(flags);
        ci.renderPass = rp->handle;
        ci.attachmentCount = imageless
                                 ? fb_atts_ci.attachmentImageInfoCount
                                 : static_cast<uint32_t>(views.size());
        ci.pAttachments = (!imageless && !views.empty()) ? views.data() : nullptr;
        ci.width = width;
        ci.height = height;
        ci.layers = layers;

        VkFramebuffer fb = VK_NULL_HANDLE;
        const VkResult res = svc.vk->vkCreateFramebuffer(svc.device, &ci, nullptr, &fb);
        if (res != VK_SUCCESS || fb == VK_NULL_HANDLE) {
            return make_reply((res != VK_SUCCESS) ? res : VK_ERROR_OUT_OF_DEVICE_MEMORY, serial);
        }
        std::vector<uint64_t> owned_view_ids;
        if (!imageless) {
            for (uint64_t vid : view_ids) {
                if (auto* v = table.find_image_view(vid)) {
                    ++v->fb_ref_count;
                }
            }
            owned_view_ids = std::move(view_ids);
        }
        const uint64_t id = table.add_framebuffer(allocation, VulkanResourceTable::FramebufferEntry{
            .handle = fb,
            .render_pass_id = rp_id,
            .compat_sig = rp->compat_sig,
            .width = ci.width,
            .height = ci.height,
            .layers = ci.layers,
            .imageless_attachment_extents = std::move(imageless_attachment_extents),
            .imageless_attachment_usages = std::move(imageless_attachment_usages),
            .imageless_attachment_flags = std::move(imageless_attachment_flags),
            .view_ids = std::move(owned_view_ids),
            .image_ids = std::move(fb_image_ids),
        });
        VkWireWriter rw;
        (void)rw.write_pod(id);
        return rw.finish_reply(VK_SUCCESS, serial);
    }

    std::vector<uint8_t> handle_create_compute_pipelines(VkWireReader& reader, uint64_t serial) {
        uint64_t unused_cache_id = 0ULL;
        uint32_t count = 0u;
        if (!reader.read_pod(unused_cache_id) || !reader.read_pod(count) ||
            count == 0u || count > kMaxPipelineBatch) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }
        (void)unused_cache_id;
        if (!table.can_allocate_pipeline(count)) {
            return make_reply(VK_ERROR_OUT_OF_DEVICE_MEMORY, serial);
        }
        VulkanHandleReservation allocation(table.live_counters(), count);
        if (!allocation) {
            return make_reply(VK_ERROR_OUT_OF_DEVICE_MEMORY, serial);
        }

        std::deque<std::string> entry_names;
        std::deque<DecodedSpecInfo> specs;
        std::vector<VkComputePipelineCreateInfo> cis;
        std::vector<uint32_t> batch_flags;
        std::vector<std::shared_ptr<const VulkanResourceTable::PipelineLayoutDef>> batch_layout_defs;
        std::vector<std::vector<uint32_t>> batch_used_sets;
        std::vector<std::vector<SpirvDescriptorBindingUse>> batch_used_bindings;
        cis.reserve(count);
        batch_flags.reserve(count);
        batch_layout_defs.reserve(count);
        batch_used_sets.reserve(count);
        batch_used_bindings.reserve(count);

        for (uint32_t i = 0u; i < count; ++i) {
            uint32_t flags = 0u;
            uint32_t stage_flags = 0u;
            uint32_t stage_bit = 0u;
            uint64_t module_id = 0ULL;
            std::string_view entry_sv;
            uint32_t has_spec = 0u;
            const uint32_t allowed_comp_stage_flags =
                (table.services().subgroup_size_control_enabled
                     ? static_cast<uint32_t>(VK_PIPELINE_SHADER_STAGE_CREATE_ALLOW_VARYING_SUBGROUP_SIZE_BIT)
                     : 0u) |
                (table.services().compute_full_subgroups_enabled
                     ? static_cast<uint32_t>(VK_PIPELINE_SHADER_STAGE_CREATE_REQUIRE_FULL_SUBGROUPS_BIT)
                     : 0u);
            if (!reader.read_pod(flags) || !reader.read_pod(stage_flags) ||
                !reader.read_pod(stage_bit) || !reader.read_pod(module_id) ||
                !reader.read_string(entry_sv, 1024u) || !reader.read_pod(has_spec) ||
                (flags & ~kAllowedComputePipelineCreateFlags) != 0u ||
                (stage_flags & ~allowed_comp_stage_flags) != 0u ||
                stage_bit != static_cast<uint32_t>(VK_SHADER_STAGE_COMPUTE_BIT)) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
            const auto* mod = table.find_shader_module(module_id);
            if (mod == nullptr || mod->handle == VK_NULL_HANDLE) {
                return make_reply(VK_ERROR_UNKNOWN, serial);
            }
            const auto* ep = mod->static_use.find(stage_bit, entry_sv);
            if (ep == nullptr) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
            auto& spec = specs.emplace_back();
            if (!read_specialization_info(reader, has_spec, spec)) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
            uint64_t layout_id = 0ULL;
            uint64_t base_pipe_id = 0ULL;
            int32_t base_idx = -1;
            if (!reader.read_pod(layout_id) || !reader.read_pod(base_pipe_id) ||
                !reader.read_pod(base_idx)) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
            const auto* layout = table.find_pipeline_layout(layout_id);
            if (layout == nullptr || layout->handle == VK_NULL_HANDLE || !layout->def) {
                return make_reply(VK_ERROR_UNKNOWN, serial);
            }
            if (!validate_entry_point_against_layout(
                    *ep, *layout->def, stage_bit, table.services(), spec.active ? &spec.vk_spec : nullptr)) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
            VkPipeline base_pipe = VK_NULL_HANDLE;
            const VkResult base_res = validate_and_resolve_pipeline_base(
                table,
                static_cast<uint32_t>(VK_PIPELINE_BIND_POINT_COMPUTE),
                flags,
                batch_flags,
                base_pipe_id,
                base_idx,
                base_pipe);
            if (base_res != VK_SUCCESS) {
                return make_reply(base_res, serial);
            }
            batch_flags.push_back(flags);
            batch_layout_defs.push_back(layout->def);
            batch_used_sets.push_back(ep->used_descriptor_sets);
            batch_used_bindings.push_back(ep->used_bindings);
            auto& entry_str = entry_names.emplace_back(entry_sv);
            VkComputePipelineCreateInfo ci{};
            ci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
            ci.flags = static_cast<VkPipelineCreateFlags>(flags);
            ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            ci.stage.flags = static_cast<VkPipelineShaderStageCreateFlags>(stage_flags);
            ci.stage.stage = static_cast<VkShaderStageFlagBits>(stage_bit);
            ci.stage.module = mod->handle;
            ci.stage.pName = entry_str.c_str();
            ci.stage.pSpecializationInfo = spec.active ? &spec.vk_spec : nullptr;
            ci.layout = layout->handle;
            ci.basePipelineHandle = base_pipe;
            ci.basePipelineIndex = base_idx;
            cis.push_back(ci);
        }
        if (!reader.at_end()) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }

        const auto& svc = table.services();
        std::vector<VkPipeline> pipes(count, VK_NULL_HANDLE);
        const VkResult res = svc.vk->vkCreateComputePipelines(
            svc.device, svc.pipeline_cache, count, cis.data(), nullptr, pipes.data());
        const bool partial = (res == VK_PIPELINE_COMPILE_REQUIRED);
        if (res != VK_SUCCESS && !partial) {
            for (VkPipeline p : pipes) {
                if (p != VK_NULL_HANDLE) {
                    svc.vk->vkDestroyPipeline(svc.device, p, nullptr);
                }
            }
            return make_reply(res, serial);
        }
        std::vector<uint64_t> ids(count, 0ULL);
        uint64_t compiled_now = 0ULL;
        for (uint32_t idx = 0u; idx < count; ++idx) {
            const VkPipeline p = pipes[idx];
            if (p == VK_NULL_HANDLE) {
                if (!partial) {
                    for (uint32_t j = 0u; j < idx; ++j) {
                        if (ids[j] != 0ULL) {
                            if (auto* pe = table.find_pipeline(ids[j])) {
                                svc.vk->vkDestroyPipeline(svc.device, pe->handle, nullptr);
                                table.track_live_handle(-1);
                            }
                            (void)table.erase_pipeline(ids[j]);
                        }
                    }
                    for (uint32_t j = idx + 1u; j < count; ++j) {
                        if (pipes[j] != VK_NULL_HANDLE) {
                            svc.vk->vkDestroyPipeline(svc.device, pipes[j], nullptr);
                        }
                    }
                    return make_reply(VK_ERROR_OUT_OF_DEVICE_MEMORY, serial);
                }
                continue;
            }
            ++compiled_now;
            ids[idx] = table.add_pipeline(allocation, VulkanResourceTable::PipelineEntry{
                .handle = p,
                .bind_point = static_cast<uint32_t>(VK_PIPELINE_BIND_POINT_COMPUTE),
                .allows_derivatives = (batch_flags[idx] & VK_PIPELINE_CREATE_ALLOW_DERIVATIVES_BIT) != 0u,
                .allow_dispatch_base = (batch_flags[idx] & VK_PIPELINE_CREATE_DISPATCH_BASE_BIT) != 0u,
                .vertex_bindings_needed = {},
                .vertex_binding_min_stride = {},
                .layout_def = std::move(batch_layout_defs[idx]),
                .used_descriptor_sets = std::move(batch_used_sets[idx]),
                .used_bindings = std::move(batch_used_bindings[idx]),
            });
        }
        if (compiled_now > 0ULL) {
            if (svc.async_pipeline_compiles != nullptr) {
                svc.async_pipeline_compiles->fetch_add(compiled_now, std::memory_order_relaxed);
            }
            if (svc.on_pipelines_compiled) {
                svc.on_pipelines_compiled(compiled_now);
            }
        }
        VkWireWriter rw;
        (void)rw.write_array<uint64_t>(ids);
        return rw.finish_reply(static_cast<int32_t>(res), serial);
    }

    std::vector<uint8_t> handle_create_graphics_pipelines(VkWireReader& reader, uint64_t serial) {
        uint64_t unused_cache_id = 0ULL;
        uint32_t count = 0u;
        if (!reader.read_pod(unused_cache_id) || !reader.read_pod(count) ||
            count == 0u || count > 128u) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }
        (void)unused_cache_id;
        if (!table.can_allocate_pipeline(count)) {
            return make_reply(VK_ERROR_OUT_OF_DEVICE_MEMORY, serial);
        }
        VulkanHandleReservation allocation(table.live_counters(), count);
        if (!allocation) {
            return make_reply(VK_ERROR_OUT_OF_DEVICE_MEMORY, serial);
        }
        const auto& svc = table.services();

        std::deque<std::string> name_arena;
        std::deque<DecodedSpecInfo> spec_arena;
        std::deque<std::vector<VkPipelineShaderStageCreateInfo>> stages_arena;
        std::deque<std::vector<VkVertexInputBindingDescription>> vi_bindings_arena;
        std::deque<std::vector<VkVertexInputAttributeDescription>> vi_attrs_arena;
        std::deque<VkPipelineVertexInputStateCreateInfo> vi_arena;
        std::deque<VkPipelineInputAssemblyStateCreateInfo> ia_arena;
        std::deque<VkPipelineTessellationStateCreateInfo> tess_arena;
        std::deque<std::vector<VkViewport>> vp_vec_arena;
        std::deque<std::vector<VkRect2D>> sc_vec_arena;
        std::deque<VkPipelineViewportStateCreateInfo> vp_arena;
        std::deque<VkPipelineRasterizationStateCreateInfo> rs_arena;
        std::deque<std::vector<VkSampleMask>> mask_arena;
        std::deque<VkPipelineMultisampleStateCreateInfo> ms_arena;
        std::deque<VkPipelineDepthStencilStateCreateInfo> ds_arena;
        std::deque<std::vector<VkPipelineColorBlendAttachmentState>> cb_att_arena;
        std::deque<VkPipelineColorBlendStateCreateInfo> cb_arena;
        std::deque<std::vector<VkDynamicState>> dyn_vec_arena;
        std::deque<VkPipelineDynamicStateCreateInfo> dyn_arena;
        std::deque<std::vector<VkFormat>> ren_fmts_arena;
        std::deque<VkPipelineRenderingCreateInfo> ren_arena;

        std::vector<VkGraphicsPipelineCreateInfo> cis;
        std::vector<uint32_t> batch_flags;
        std::vector<uint32_t> batch_topologies;
        std::vector<bool> batch_restarts;
        std::vector<bool> batch_dyn_topos;
        std::vector<bool> batch_dyn_restarts;
        struct GfxPipeMeta {
            uint32_t dynamic_state_mask = 0u;
            uint32_t static_viewport_count = 0u;
            uint32_t static_scissor_count = 0u;
            uint32_t static_polygon_mode = 0u;
            uint32_t static_cull_mode = 0u;
            bool static_rasterizer_discard = false;
            bool static_depth_bias_enable = false;
            bool static_depth_test_enable = false;
            bool static_depth_bounds_test_enable = false;
            bool static_stencil_test_enable = false;
            bool uses_blend_constants = false;
            bool has_geom_or_tess = false;
            bool can_emit_point_size = true;
            bool uses_dynamic_rendering = false;
            uint32_t render_pass_subpass = 0u;
            std::shared_ptr<const VulkanResourceTable::RenderPassCompatSig> render_pass_compat_sig;
            uint32_t rasterization_samples = 1u;
            uint32_t dyn_rendering_view_mask = 0u;
            std::vector<uint32_t> dyn_rendering_color_formats{};
            uint32_t dyn_rendering_depth_format = 0u;
            uint32_t dyn_rendering_stencil_format = 0u;
            std::unordered_map<uint32_t, uint64_t> vertex_binding_min_stride;
        };
        std::vector<VulkanResourceTable::VertexBindingMask> batch_vb_needed;
        std::vector<GfxPipeMeta> batch_meta;
        std::vector<std::shared_ptr<const VulkanResourceTable::PipelineLayoutDef>> batch_layout_defs;
        std::vector<std::vector<uint32_t>> batch_used_sets;
        std::vector<std::vector<SpirvDescriptorBindingUse>> batch_used_bindings;
        cis.reserve(count);
        batch_flags.reserve(count);
        batch_topologies.reserve(count);
        batch_restarts.reserve(count);
        batch_dyn_topos.reserve(count);
        batch_dyn_restarts.reserve(count);
        batch_vb_needed.reserve(count);
        batch_meta.reserve(count);
        batch_layout_defs.reserve(count);
        batch_used_sets.reserve(count);
        batch_used_bindings.reserve(count);
        const uint32_t max_vb_bindings =
            (svc.host_caps.max_vertex_input_bindings > 0u) ? svc.host_caps.max_vertex_input_bindings : 32u;

        for (uint32_t i = 0u; i < count; ++i) {
            uint32_t flags = 0u;
            uint32_t stage_count = 0u;
            if (!reader.read_pod(flags) || !reader.read_pod(stage_count) ||
                (flags & ~kAllowedPipelineCreateFlags) != 0u ||
                stage_count == 0u || stage_count > kMaxShaderStages) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
            auto& stages = stages_arena.emplace_back();
            stages.reserve(stage_count);
            std::vector<uint32_t> pipe_used_sets;
            std::vector<SpirvDescriptorBindingUse> pipe_used_bindings;
            std::vector<std::pair<uint32_t, const SpirvEntryPointUse*>> stage_eps;
            stage_eps.reserve(stage_count);
            uint32_t seen_stage_bits = 0u;
            bool stage_has_input_attachment_cap = false;
            for (uint32_t s = 0u; s < stage_count; ++s) {
                uint32_t st_flags = 0u;
                uint32_t st_bit = 0u;
                uint64_t mod_id = 0ULL;
                std::string_view entry_sv;
                uint32_t has_spec = 0u;
                const uint32_t allowed_gfx_stage_flags =
                    table.services().subgroup_size_control_enabled
                        ? static_cast<uint32_t>(VK_PIPELINE_SHADER_STAGE_CREATE_ALLOW_VARYING_SUBGROUP_SIZE_BIT)
                        : 0u;
                if (!reader.read_pod(st_flags) || !reader.read_pod(st_bit) ||
                    !reader.read_pod(mod_id) || !reader.read_string(entry_sv, 1024u) ||
                    !reader.read_pod(has_spec) ||
                    (st_flags & ~allowed_gfx_stage_flags) != 0u ||
                    std::popcount(st_bit) != 1 ||
                    (st_bit & ~static_cast<uint32_t>(VK_SHADER_STAGE_ALL_GRAPHICS)) != 0u ||
                    (seen_stage_bits & st_bit) != 0u) {
                    return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                }
                seen_stage_bits |= st_bit;
                const auto* mod = table.find_shader_module(mod_id);
                if (mod == nullptr || mod->handle == VK_NULL_HANDLE) {
                    return make_reply(VK_ERROR_UNKNOWN, serial);
                }
                const auto* ep = mod->static_use.find(st_bit, entry_sv);
                if (ep == nullptr) {
                    return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                }
                if (std::binary_search(
                        mod->static_use.capabilities.begin(),
                        mod->static_use.capabilities.end(),
                        40u /* SpvCapabilityInputAttachment */)) {
                    stage_has_input_attachment_cap = true;
                }
                stage_eps.emplace_back(st_bit, ep);
                pipe_used_sets.insert(
                    pipe_used_sets.end(),
                    ep->used_descriptor_sets.begin(),
                    ep->used_descriptor_sets.end());
                pipe_used_bindings.insert(
                    pipe_used_bindings.end(),
                    ep->used_bindings.begin(),
                    ep->used_bindings.end());
                auto& spec = spec_arena.emplace_back();
                if (!read_specialization_info(reader, has_spec, spec)) {
                    return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                }
                auto& ename = name_arena.emplace_back(entry_sv);
                VkPipelineShaderStageCreateInfo ss{};
                ss.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
                ss.flags = static_cast<VkPipelineShaderStageCreateFlags>(st_flags);
                ss.stage = static_cast<VkShaderStageFlagBits>(st_bit);
                ss.module = mod->handle;
                ss.pName = ename.c_str();
                ss.pSpecializationInfo = spec.active ? &spec.vk_spec : nullptr;
                stages.push_back(ss);
            }
            std::sort(pipe_used_sets.begin(), pipe_used_sets.end());
            pipe_used_sets.erase(
                std::unique(pipe_used_sets.begin(), pipe_used_sets.end()), pipe_used_sets.end());
            std::sort(pipe_used_bindings.begin(), pipe_used_bindings.end());
            pipe_used_bindings.erase(
                std::unique(pipe_used_bindings.begin(), pipe_used_bindings.end()), pipe_used_bindings.end());

            const bool has_tcs = (seen_stage_bits & VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT) != 0u;
            const bool has_tes = (seen_stage_bits & VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT) != 0u;
            if ((seen_stage_bits & VK_SHADER_STAGE_VERTEX_BIT) == 0u || has_tcs != has_tes) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
            const uint64_t fbits = svc.host_caps.feature_bits;

            VkGraphicsPipelineCreateInfo gp{};
            gp.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
            gp.flags = static_cast<VkPipelineCreateFlags>(flags);
            gp.stageCount = static_cast<uint32_t>(stages.size());
            gp.pStages = stages.data();

            uint8_t has_vi = 0u;
            if (!reader.read_pod(has_vi) || has_vi == 0u) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
            VulkanResourceTable::VertexBindingMask vb_needed{};
            vb_needed.reset(max_vb_bindings);
            std::unordered_map<uint32_t, uint64_t> vb_min_stride;
            std::unordered_map<uint32_t, uint32_t> attr_format_by_loc;
            {
                uint32_t vi_flags = 0u;
                std::vector<vk_wire::WireVertexInputBinding> wb;
                std::vector<vk_wire::WireVertexInputAttribute> wa;
                if (!reader.read_pod(vi_flags) || !reader.read_array(wb, 64u) ||
                    !reader.read_array(wa, 128u) || vi_flags != 0u) {
                    return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                }
                VulkanResourceTable::VertexBindingMask declared_bindings{};
                declared_bindings.reset(max_vb_bindings);
                auto& vb = vi_bindings_arena.emplace_back();
                vb.reserve(wb.size());
                for (const auto& b : wb) {
                    if (b.binding >= max_vb_bindings ||
                        declared_bindings.test(b.binding) ||
                        b.input_rate > static_cast<uint32_t>(VK_VERTEX_INPUT_RATE_INSTANCE) ||
                        (svc.has_device_limits && b.stride > svc.device_limits.maxVertexInputBindingStride)) {
                        return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                    }
                    declared_bindings.set(b.binding);
                    vb_needed.set(b.binding);
                    vb.push_back(VkVertexInputBindingDescription{
                        b.binding, b.stride, static_cast<VkVertexInputRate>(b.input_rate)});
                }
                auto& va = vi_attrs_arena.emplace_back();
                va.reserve(wa.size());
                for (const auto& a : wa) {
                    const uint32_t loc_span = is_64bit_two_loc_vk_format(a.format) ? 2u : 1u;
                    if (a.binding >= max_vb_bindings || !declared_bindings.test(a.binding) ||
                        !is_valid_core_vk_format(a.format) ||
                        is_compressed_core_vk_format(a.format) ||
                        is_depth_or_stencil_format(a.format) ||
                        (svc.has_device_limits &&
                         (uint64_t{a.location} + uint64_t{loc_span} > svc.device_limits.maxVertexInputAttributes ||
                          a.offset > svc.device_limits.maxVertexInputAttributeOffset))) {
                        return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                    }
                    for (uint32_t d = 0u; d < loc_span; ++d) {
                        if (!attr_format_by_loc.emplace(a.location + d, a.format).second) {
                            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                        }
                    }
                    if (svc.physical_device != VK_NULL_HANDLE &&
                        svc.vk->vkGetPhysicalDeviceFormatProperties != nullptr) {
                        VkFormatProperties fp{};
                        svc.vk->vkGetPhysicalDeviceFormatProperties(
                            svc.physical_device, static_cast<VkFormat>(a.format), &fp);
                        if ((fp.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT) == 0u) {
                            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                        }
                    }
                    va.push_back(VkVertexInputAttributeDescription{
                        a.location, a.binding, static_cast<VkFormat>(a.format), a.offset});
                    const uint64_t attr_extent =
                        uint64_t{a.offset} + uint64_t{uncompressed_color_texel_bytes(a.format)};
                    auto& cur_min = vb_min_stride[a.binding];
                    if (attr_extent > cur_min) {
                        cur_min = attr_extent;
                    }
                }
                auto& vi = vi_arena.emplace_back();
                vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
                vi.flags = static_cast<VkPipelineVertexInputStateCreateFlags>(vi_flags);
                vi.vertexBindingDescriptionCount = static_cast<uint32_t>(vb.size());
                vi.pVertexBindingDescriptions = vb.empty() ? nullptr : vb.data();
                vi.vertexAttributeDescriptionCount = static_cast<uint32_t>(va.size());
                vi.pVertexAttributeDescriptions = va.empty() ? nullptr : va.data();
                gp.pVertexInputState = &vi;
            }
            batch_vb_needed.push_back(std::move(vb_needed));

            uint8_t has_ia = 0u;
            if (!reader.read_pod(has_ia) || has_ia == 0u) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
            {
                uint32_t ia_flags = 0u;
                uint32_t topology = 0u;
                uint32_t restart = 0u;
                if (!reader.read_pod(ia_flags) || !reader.read_pod(topology) || !reader.read_pod(restart) ||
                    ia_flags != 0u || topology > static_cast<uint32_t>(VK_PRIMITIVE_TOPOLOGY_PATCH_LIST)) {
                    return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                }
                if (topology >= static_cast<uint32_t>(VK_PRIMITIVE_TOPOLOGY_LINE_LIST_WITH_ADJACENCY) &&
                    topology <= static_cast<uint32_t>(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP_WITH_ADJACENCY) &&
                    (fbits & kVkFeatGeometryShader) == 0ULL) {
                    return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                }
                if (topology == static_cast<uint32_t>(VK_PRIMITIVE_TOPOLOGY_PATCH_LIST) &&
                    (fbits & kVkFeatTessellationShader) == 0ULL) {
                    return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                }
                const bool is_list_topo =
                    topology == static_cast<uint32_t>(VK_PRIMITIVE_TOPOLOGY_POINT_LIST) ||
                    topology == static_cast<uint32_t>(VK_PRIMITIVE_TOPOLOGY_LINE_LIST) ||
                    topology == static_cast<uint32_t>(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST) ||
                    topology == static_cast<uint32_t>(VK_PRIMITIVE_TOPOLOGY_LINE_LIST_WITH_ADJACENCY) ||
                    topology == static_cast<uint32_t>(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST_WITH_ADJACENCY) ||
                    topology == static_cast<uint32_t>(VK_PRIMITIVE_TOPOLOGY_PATCH_LIST);
                if (restart != 0u && is_list_topo) {
                    return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                }
                auto& ia = ia_arena.emplace_back();
                ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
                ia.flags = static_cast<VkPipelineInputAssemblyStateCreateFlags>(ia_flags);
                ia.topology = static_cast<VkPrimitiveTopology>(topology);
                ia.primitiveRestartEnable = (restart != 0u) ? VK_TRUE : VK_FALSE;
                gp.pInputAssemblyState = &ia;
            }

            uint8_t has_tess = 0u;
            if (!reader.read_pod(has_tess)) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
            if (has_tess != 0u) {
                uint32_t t_flags = 0u;
                uint32_t patch_cp = 0u;
                if (!reader.read_pod(t_flags) || !reader.read_pod(patch_cp)) {
                    return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                }
                // Per Vulkan spec (VkGraphicsPipelineCreateInfo), pTessellationState is ignored
                // unless the pipeline includes both tessellation control and evaluation stages.
                if (has_tcs) {
                    if (t_flags != 0u || patch_cp == 0u ||
                        (svc.has_device_limits && patch_cp > svc.device_limits.maxTessellationPatchSize)) {
                        return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                    }
                    auto& tess = tess_arena.emplace_back();
                    tess.sType = VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_STATE_CREATE_INFO;
                    tess.flags = static_cast<VkPipelineTessellationStateCreateFlags>(t_flags);
                    tess.patchControlPoints = patch_cp;
                    gp.pTessellationState = &tess;
                }
            } else if (has_tcs) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }

            uint8_t has_vp = 0u;
            if (!reader.read_pod(has_vp)) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
            if (has_vp != 0u) {
                uint32_t vp_flags = 0u;
                uint32_t vp_count = 0u;
                std::vector<vk_wire::WireViewport> w_vps;
                uint32_t sc_count = 0u;
                std::vector<vk_wire::WireRect2D> w_scs;
                if (!reader.read_pod(vp_flags) || !reader.read_pod(vp_count) ||
                    !reader.read_array(w_vps, 16u) || !reader.read_pod(sc_count) ||
                    !reader.read_array(w_scs, 16u) || vp_flags != 0u ||
                    vp_count > 16u || sc_count > 16u) {
                    return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                }
                if ((!w_vps.empty() && w_vps.size() != vp_count) ||
                    (!w_scs.empty() && w_scs.size() != sc_count)) {
                    return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                }
                auto& vps = vp_vec_arena.emplace_back();
                vps.reserve(w_vps.size());
                for (const auto& v : w_vps) {
                    vps.push_back(VkViewport{v.x, v.y, v.width, v.height, v.min_depth, v.max_depth});
                }
                auto& scs = sc_vec_arena.emplace_back();
                scs.reserve(w_scs.size());
                for (const auto& r : w_scs) {
                    scs.push_back(VkRect2D{{r.x, r.y}, {r.width, r.height}});
                }
                auto& vp = vp_arena.emplace_back();
                vp.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
                vp.flags = static_cast<VkPipelineViewportStateCreateFlags>(vp_flags);
                vp.viewportCount = vp_count;
                vp.pViewports = vps.empty() ? nullptr : vps.data();
                vp.scissorCount = sc_count;
                vp.pScissors = scs.empty() ? nullptr : scs.data();
                gp.pViewportState = &vp;
            }

            uint8_t has_rs = 0u;
            if (!reader.read_pod(has_rs) || has_rs == 0u) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
            {
                uint32_t rs_flags = 0u;
                uint32_t depth_clamp = 0u;
                uint32_t discard = 0u;
                uint32_t poly_mode = 0u;
                uint32_t cull_mode = 0u;
                uint32_t front_face = 0u;
                uint32_t bias_enable = 0u;
                float bias_const = 0.0f;
                float bias_clamp = 0.0f;
                float bias_slope = 0.0f;
                float line_width = 1.0f;
                if (!reader.read_pod(rs_flags) || !reader.read_pod(depth_clamp) ||
                    !reader.read_pod(discard) || !reader.read_pod(poly_mode) ||
                    !reader.read_pod(cull_mode) || !reader.read_pod(front_face) ||
                    !reader.read_pod(bias_enable) || !reader.read_pod(bias_const) ||
                    !reader.read_pod(bias_clamp) || !reader.read_pod(bias_slope) ||
                    !reader.read_pod(line_width) ||
                    rs_flags != 0u ||
                    (depth_clamp != 0u && (fbits & kVkFeatDepthClamp) == 0ULL) ||
                    poly_mode > static_cast<uint32_t>(VK_POLYGON_MODE_POINT) ||
                    (poly_mode != static_cast<uint32_t>(VK_POLYGON_MODE_FILL) &&
                     (fbits & kVkFeatFillModeNonSolid) == 0ULL) ||
                    (cull_mode & ~static_cast<uint32_t>(VK_CULL_MODE_FRONT_AND_BACK)) != 0u ||
                    front_face > static_cast<uint32_t>(VK_FRONT_FACE_CLOCKWISE)) {
                    return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                }
                auto& rs = rs_arena.emplace_back();
                rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
                rs.flags = static_cast<VkPipelineRasterizationStateCreateFlags>(rs_flags);
                rs.depthClampEnable = (depth_clamp != 0u) ? VK_TRUE : VK_FALSE;
                rs.rasterizerDiscardEnable = (discard != 0u) ? VK_TRUE : VK_FALSE;
                rs.polygonMode = static_cast<VkPolygonMode>(poly_mode);
                rs.cullMode = static_cast<VkCullModeFlags>(cull_mode);
                rs.frontFace = static_cast<VkFrontFace>(front_face);
                rs.depthBiasEnable = (bias_enable != 0u) ? VK_TRUE : VK_FALSE;
                rs.depthBiasConstantFactor = bias_const;
                rs.depthBiasClamp = bias_clamp;
                rs.depthBiasSlopeFactor = bias_slope;
                rs.lineWidth = line_width;
                gp.pRasterizationState = &rs;
            }

            uint8_t has_ms = 0u;
            if (!reader.read_pod(has_ms)) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
            if (has_ms != 0u) {
                uint32_t ms_flags = 0u;
                uint32_t rast_samples = 1u;
                uint32_t sample_shading = 0u;
                float min_sample_shading = 0.0f;
                uint32_t alpha_cov = 0u;
                uint32_t alpha_one = 0u;
                std::vector<uint32_t> sample_mask;
                if (!reader.read_pod(ms_flags) || !reader.read_pod(rast_samples) ||
                    !reader.read_pod(sample_shading) || !reader.read_pod(min_sample_shading) ||
                    !reader.read_pod(alpha_cov) || !reader.read_pod(alpha_one) ||
                    !reader.read_array(sample_mask, 4u) ||
                    ms_flags != 0u ||
                    std::popcount(rast_samples) != 1 ||
                    rast_samples > static_cast<uint32_t>(VK_SAMPLE_COUNT_64_BIT) ||
                    (sample_shading != 0u &&
                     ((fbits & kVkFeatSampleRateShading) == 0ULL ||
                      !std::isfinite(min_sample_shading) ||
                      min_sample_shading < 0.0f || min_sample_shading > 1.0f)) ||
                    (alpha_one != 0u && (fbits & kVkFeatAlphaToOne) == 0ULL)) {
                    return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                }
                if (!sample_mask.empty() && sample_mask.size() < ((rast_samples <= 32u) ? 1u : 2u)) {
                    return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                }
                auto& sm = mask_arena.emplace_back(std::move(sample_mask));
                auto& ms = ms_arena.emplace_back();
                ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
                ms.flags = static_cast<VkPipelineMultisampleStateCreateFlags>(ms_flags);
                ms.rasterizationSamples = static_cast<VkSampleCountFlagBits>(rast_samples);
                ms.sampleShadingEnable = (sample_shading != 0u) ? VK_TRUE : VK_FALSE;
                ms.minSampleShading = min_sample_shading;
                ms.pSampleMask = sm.empty() ? nullptr : sm.data();
                ms.alphaToCoverageEnable = (alpha_cov != 0u) ? VK_TRUE : VK_FALSE;
                ms.alphaToOneEnable = (alpha_one != 0u) ? VK_TRUE : VK_FALSE;
                gp.pMultisampleState = &ms;
            }

            uint8_t has_ds = 0u;
            if (!reader.read_pod(has_ds)) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
            if (has_ds != 0u) {
                uint32_t ds_flags = 0u;
                uint32_t dt_en = 0u;
                uint32_t dw_en = 0u;
                uint32_t d_op = 0u;
                uint32_t db_en = 0u;
                uint32_t st_en = 0u;
                vk_wire::WireStencilOpState w_front{};
                vk_wire::WireStencilOpState w_back{};
                float min_db = 0.0f;
                float max_db = 1.0f;
                auto valid_stencil = [](const vk_wire::WireStencilOpState& s) noexcept {
                    return s.fail_op <= static_cast<uint32_t>(VK_STENCIL_OP_DECREMENT_AND_WRAP) &&
                           s.pass_op <= static_cast<uint32_t>(VK_STENCIL_OP_DECREMENT_AND_WRAP) &&
                           s.depth_fail_op <= static_cast<uint32_t>(VK_STENCIL_OP_DECREMENT_AND_WRAP) &&
                           s.compare_op <= static_cast<uint32_t>(VK_COMPARE_OP_ALWAYS);
                };
                if (!reader.read_pod(ds_flags) || !reader.read_pod(dt_en) ||
                    !reader.read_pod(dw_en) || !reader.read_pod(d_op) ||
                    !reader.read_pod(db_en) || !reader.read_pod(st_en) ||
                    !reader.read_pod(w_front) || !reader.read_pod(w_back) ||
                    !reader.read_pod(min_db) || !reader.read_pod(max_db) ||
                    ds_flags != 0u ||
                    d_op > static_cast<uint32_t>(VK_COMPARE_OP_ALWAYS) ||
                    (db_en != 0u && (fbits & kVkFeatDepthBounds) == 0ULL) ||
                    !valid_stencil(w_front) || !valid_stencil(w_back)) {
                    return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                }
                auto to_stencil = [](const vk_wire::WireStencilOpState& s) {
                    return VkStencilOpState{
                        static_cast<VkStencilOp>(s.fail_op),
                        static_cast<VkStencilOp>(s.pass_op),
                        static_cast<VkStencilOp>(s.depth_fail_op),
                        static_cast<VkCompareOp>(s.compare_op),
                        s.compare_mask,
                        s.write_mask,
                        s.reference,
                    };
                };
                auto& ds = ds_arena.emplace_back();
                ds.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
                ds.flags = static_cast<VkPipelineDepthStencilStateCreateFlags>(ds_flags);
                ds.depthTestEnable = (dt_en != 0u) ? VK_TRUE : VK_FALSE;
                ds.depthWriteEnable = (dw_en != 0u) ? VK_TRUE : VK_FALSE;
                ds.depthCompareOp = static_cast<VkCompareOp>(d_op);
                ds.depthBoundsTestEnable = (db_en != 0u) ? VK_TRUE : VK_FALSE;
                ds.stencilTestEnable = (st_en != 0u) ? VK_TRUE : VK_FALSE;
                ds.front = to_stencil(w_front);
                ds.back = to_stencil(w_back);
                ds.minDepthBounds = min_db;
                ds.maxDepthBounds = max_db;
                gp.pDepthStencilState = &ds;
            }

            uint8_t has_cb = 0u;
            if (!reader.read_pod(has_cb)) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
            if (has_cb != 0u) {
                uint32_t cb_flags = 0u;
                uint32_t logic_en = 0u;
                uint32_t logic_op = 0u;
                std::array<float, 4> blend_consts{};
                std::vector<vk_wire::WireColorBlendAttachment> w_atts;
                if (!reader.read_pod(cb_flags) || !reader.read_pod(logic_en) ||
                    !reader.read_pod(logic_op) || !reader.read_pod(blend_consts) ||
                    !reader.read_array(w_atts, 16u) ||
                    cb_flags != 0u ||
                    (logic_en != 0u &&
                     ((fbits & kVkFeatLogicOp) == 0ULL ||
                      logic_op > static_cast<uint32_t>(VK_LOGIC_OP_SET)))) {
                    return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                }
                auto valid_blend_factor = [&](uint32_t bf) noexcept {
                    if (bf > static_cast<uint32_t>(VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA)) {
                        return false;
                    }
                    if (bf >= static_cast<uint32_t>(VK_BLEND_FACTOR_SRC1_COLOR) &&
                        (fbits & kVkFeatDualSrcBlend) == 0ULL) {
                        return false;
                    }
                    return true;
                };
                auto& cba = cb_att_arena.emplace_back();
                cba.reserve(w_atts.size());
                for (size_t k = 0u; k < w_atts.size(); ++k) {
                    const auto& a = w_atts[k];
                    if (!valid_blend_factor(a.src_color) || !valid_blend_factor(a.dst_color) ||
                        !valid_blend_factor(a.src_alpha) || !valid_blend_factor(a.dst_alpha) ||
                        a.color_op > static_cast<uint32_t>(VK_BLEND_OP_MAX) ||
                        a.alpha_op > static_cast<uint32_t>(VK_BLEND_OP_MAX) ||
                        (a.color_write_mask & ~0xFu) != 0u) {
                        return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                    }
                    if (k > 0u && (fbits & kVkFeatIndependentBlend) == 0ULL &&
                        (a.blend_enable != w_atts[0].blend_enable ||
                         a.src_color != w_atts[0].src_color || a.dst_color != w_atts[0].dst_color ||
                         a.color_op != w_atts[0].color_op || a.src_alpha != w_atts[0].src_alpha ||
                         a.dst_alpha != w_atts[0].dst_alpha || a.alpha_op != w_atts[0].alpha_op ||
                         a.color_write_mask != w_atts[0].color_write_mask)) {
                        return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                    }
                    cba.push_back(VkPipelineColorBlendAttachmentState{
                        (a.blend_enable != 0u) ? VK_TRUE : VK_FALSE,
                        static_cast<VkBlendFactor>(a.src_color),
                        static_cast<VkBlendFactor>(a.dst_color),
                        static_cast<VkBlendOp>(a.color_op),
                        static_cast<VkBlendFactor>(a.src_alpha),
                        static_cast<VkBlendFactor>(a.dst_alpha),
                        static_cast<VkBlendOp>(a.alpha_op),
                        static_cast<VkColorComponentFlags>(a.color_write_mask),
                    });
                }
                auto& cb = cb_arena.emplace_back();
                cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
                cb.flags = static_cast<VkPipelineColorBlendStateCreateFlags>(cb_flags);
                cb.logicOpEnable = (logic_en != 0u) ? VK_TRUE : VK_FALSE;
                cb.logicOp = static_cast<VkLogicOp>(logic_op);
                cb.attachmentCount = static_cast<uint32_t>(cba.size());
                cb.pAttachments = cba.empty() ? nullptr : cba.data();
                std::memcpy(cb.blendConstants, blend_consts.data(), sizeof(cb.blendConstants));
                gp.pColorBlendState = &cb;
            }

            uint8_t has_dyn = 0u;
            if (!reader.read_pod(has_dyn)) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
            std::unordered_set<uint32_t> dyn_set;
            if (has_dyn != 0u) {
                uint32_t dyn_flags = 0u;
                std::vector<uint32_t> dyn_states_u32;
                if (!reader.read_pod(dyn_flags) || !reader.read_array(dyn_states_u32, 64u) ||
                    dyn_flags != 0u) {
                    return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                }
                auto& ds_vec = dyn_vec_arena.emplace_back();
                ds_vec.reserve(dyn_states_u32.size());
                for (uint32_t d : dyn_states_u32) {
                    if (!is_valid_dynamic_state(d, svc) || !dyn_set.insert(d).second) {
                        return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                    }
                    ds_vec.push_back(static_cast<VkDynamicState>(d));
                }
                if ((dyn_set.contains(static_cast<uint32_t>(VK_DYNAMIC_STATE_VIEWPORT)) &&
                     dyn_set.contains(static_cast<uint32_t>(VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT))) ||
                    (dyn_set.contains(static_cast<uint32_t>(VK_DYNAMIC_STATE_SCISSOR)) &&
                     dyn_set.contains(static_cast<uint32_t>(VK_DYNAMIC_STATE_SCISSOR_WITH_COUNT)))) {
                    return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                }
                auto& dyn = dyn_arena.emplace_back();
                dyn.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
                dyn.flags = static_cast<VkPipelineDynamicStateCreateFlags>(dyn_flags);
                dyn.dynamicStateCount = static_cast<uint32_t>(ds_vec.size());
                dyn.pDynamicStates = ds_vec.empty() ? nullptr : ds_vec.data();
                gp.pDynamicState = &dyn;
            }
            auto has_dyn_state = [&](VkDynamicState ds_enum) noexcept {
                return dyn_set.contains(static_cast<uint32_t>(ds_enum));
            };

            uint64_t layout_id = 0ULL;
            uint64_t rp_id = 0ULL;
            uint32_t subpass = 0u;
            uint64_t base_pipe_id = 0ULL;
            int32_t base_idx = -1;
            uint8_t has_ren_info = 0u;
            if (!reader.read_pod(layout_id) || !reader.read_pod(rp_id) ||
                !reader.read_pod(subpass) || !reader.read_pod(base_pipe_id) ||
                !reader.read_pod(base_idx) || !reader.read_pod(has_ren_info)) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
            const auto* layout = table.find_pipeline_layout(layout_id);
            if (layout == nullptr || layout->handle == VK_NULL_HANDLE || !layout->def) {
                return make_reply(VK_ERROR_UNKNOWN, serial);
            }
            for (const auto& [st_bit, ep] : stage_eps) {
                if (!validate_entry_point_against_layout(*ep, *layout->def, st_bit, svc)) {
                    return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                }
            }
            // Validate Vertex Input attributes + cross-stage SPIR-V interface linkage
            // (VUID-RuntimeSpirv-OpEntryPoint-08743 / 07754, VUID-VkGraphicsPipelineCreateInfo-Input-07904).
            {
                constexpr uint32_t kStageOrder[] = {
                    VK_SHADER_STAGE_VERTEX_BIT,
                    VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT,
                    VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT,
                    VK_SHADER_STAGE_GEOMETRY_BIT,
                    VK_SHADER_STAGE_FRAGMENT_BIT,
                };
                std::vector<const SpirvEntryPointUse*> ordered_eps;
                ordered_eps.reserve(stage_eps.size());
                for (uint32_t sb : kStageOrder) {
                    for (const auto& [st_bit, ep] : stage_eps) {
                        if (st_bit == sb) {
                            ordered_eps.push_back(ep);
                            break;
                        }
                    }
                }
                if (!ordered_eps.empty() && ordered_eps[0]->stage_bit == VK_SHADER_STAGE_VERTEX_BIT) {
                    for (const auto& iv : ordered_eps[0]->interface_vars) {
                        if (iv.is_output) {
                            continue;
                        }
                        for (uint32_t d = 0u; d < iv.consumed_locations; ++d) {
                            const auto ait = attr_format_by_loc.find(iv.location + d);
                            if (ait == attr_format_by_loc.end() ||
                                !spirv_var_matches_vk_format(iv, ait->second)) {
                                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                            }
                        }
                    }
                }
                auto loc_mask_for_var = [](const SpirvInterfaceVar& iv, uint32_t offset_loc) noexcept -> uint8_t {
                    if (iv.is_64bit_vec3) {
                        return ((offset_loc & 1u) == 0u) ? iv.first_loc_comp_mask : iv.last_loc_comp_mask;
                    }
                    return (offset_loc + 1u == iv.consumed_locations)
                        ? iv.last_loc_comp_mask
                        : iv.first_loc_comp_mask;
                };
                for (size_t si = 1u; si < ordered_eps.size(); ++si) {
                    const SpirvEntryPointUse* prev_ep = ordered_eps[si - 1u];
                    const SpirvEntryPointUse* next_ep = ordered_eps[si];
                    struct SlotOut {
                        uint8_t mask = 0u;
                        std::array<uint8_t, 4> comp_class{0u, 0u, 0u, 0u};
                    };
                    std::unordered_map<uint64_t, SlotOut> prev_outputs;
                    for (const auto& out_v : prev_ep->interface_vars) {
                        if (!out_v.is_output) {
                            continue;
                        }
                        for (uint32_t d = 0u; d < out_v.consumed_locations; ++d) {
                            const uint64_t key =
                                (uint64_t{out_v.is_patch ? 1u : 0u} << 32u) | uint64_t{out_v.location + d};
                            const uint8_t m = loc_mask_for_var(out_v, d);
                            auto& slot = prev_outputs[key];
                            slot.mask |= m;
                            for (uint32_t c = 0u; c < 4u; ++c) {
                                if ((m & (1u << c)) != 0u && out_v.numeric_class != 0u) {
                                    slot.comp_class[c] = out_v.numeric_class;
                                }
                            }
                        }
                    }
                    for (const auto& in_v : next_ep->interface_vars) {
                        if (in_v.is_output) {
                            continue;
                        }
                        for (uint32_t d = 0u; d < in_v.consumed_locations; ++d) {
                            const uint64_t key =
                                (uint64_t{in_v.is_patch ? 1u : 0u} << 32u) | uint64_t{in_v.location + d};
                            const uint8_t req_m = loc_mask_for_var(in_v, d);
                            const auto pit = prev_outputs.find(key);
                            if (pit == prev_outputs.end() || (pit->second.mask & req_m) != req_m) {
                                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                            }
                            if (in_v.numeric_class != 0u) {
                                for (uint32_t c = 0u; c < 4u; ++c) {
                                    if ((req_m & (1u << c)) != 0u &&
                                        pit->second.comp_class[c] != 0u &&
                                        pit->second.comp_class[c] != in_v.numeric_class) {
                                        return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                                    }
                                }
                            }
                        }
                    }
                }
            }
            gp.layout = layout->handle;
            const VulkanResourceTable::RenderPassEntry* rp_entry = nullptr;
            if (rp_id != 0ULL) {
                rp_entry = table.find_render_pass(rp_id);
                if (rp_entry == nullptr || rp_entry->handle == VK_NULL_HANDLE) {
                    return make_reply(VK_ERROR_UNKNOWN, serial);
                }
                if (subpass >= rp_entry->subpass_count) {
                    return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                }
                gp.renderPass = rp_entry->handle;
            }
            gp.subpass = subpass;
            VkPipeline base_pipe = VK_NULL_HANDLE;
            const VkResult base_res = validate_and_resolve_pipeline_base(
                table,
                static_cast<uint32_t>(VK_PIPELINE_BIND_POINT_GRAPHICS),
                flags,
                batch_flags,
                base_pipe_id,
                base_idx,
                base_pipe);
            if (base_res != VK_SUCCESS) {
                return make_reply(base_res, serial);
            }

            if (has_tcs && !has_dyn_state(VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY) &&
                gp.pInputAssemblyState->topology != VK_PRIMITIVE_TOPOLOGY_PATCH_LIST) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
            const bool has_geom = (seen_stage_bits & VK_SHADER_STAGE_GEOMETRY_BIT) != 0u;
            const SpirvEntryPointUse* vertex_ep = nullptr;
            for (const auto& [st_bit, ep] : stage_eps) {
                if (st_bit == static_cast<uint32_t>(VK_SHADER_STAGE_VERTEX_BIT)) {
                    vertex_ep = ep;
                    break;
                }
            }
            // VUID-VkGraphicsPipelineCreateInfo-topology-08773 / VUID-VkGraphicsPipelineCreateInfo-polygonMode-08774:
            // Vertex-only POINT_LIST or POLYGON_MODE_POINT pipelines must write BuiltIn PointSize
            // (maintenance5 and dynamicPrimitiveTopologyUnrestricted are off).
            const bool can_emit_point_size =
                has_tes || has_geom || (vertex_ep != nullptr && vertex_ep->writes_point_size);
            if ((gp.pInputAssemblyState->topology == VK_PRIMITIVE_TOPOLOGY_POINT_LIST ||
                 gp.pRasterizationState->polygonMode == VK_POLYGON_MODE_POINT) &&
                !can_emit_point_size) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
            const bool rasterization_active =
                has_dyn_state(VK_DYNAMIC_STATE_RASTERIZER_DISCARD_ENABLE) ||
                (gp.pRasterizationState->rasterizerDiscardEnable == VK_FALSE);
            if (!rasterization_active) {
                if ((seen_stage_bits & VK_SHADER_STAGE_FRAGMENT_BIT) != 0u) {
                    return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                }
                // Per Vulkan spec, viewport, multisample, depth/stencil, and color-blend states
                // are ignored when rasterizerDiscardEnable is VK_TRUE and not dynamic.
                gp.pViewportState = nullptr;
                gp.pMultisampleState = nullptr;
                gp.pDepthStencilState = nullptr;
                gp.pColorBlendState = nullptr;
            }
            if (!has_dyn_state(VK_DYNAMIC_STATE_LINE_WIDTH)) {
                const float lw = gp.pRasterizationState->lineWidth;
                if (!std::isfinite(lw) || lw <= 0.0f ||
                    ((fbits & kVkFeatWideLines) == 0ULL && lw != 1.0f)) {
                    return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                }
            }
            if (!has_dyn_state(VK_DYNAMIC_STATE_DEPTH_BIAS) &&
                (gp.pRasterizationState->depthBiasEnable == VK_TRUE ||
                 has_dyn_state(VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE))) {
                if (!std::isfinite(gp.pRasterizationState->depthBiasConstantFactor) ||
                    !std::isfinite(gp.pRasterizationState->depthBiasClamp) ||
                    !std::isfinite(gp.pRasterizationState->depthBiasSlopeFactor) ||
                    ((fbits & kVkFeatDepthBiasClamp) == 0ULL &&
                     gp.pRasterizationState->depthBiasClamp != 0.0f)) {
                    return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                }
            }
            if (gp.pDepthStencilState != nullptr &&
                (gp.pDepthStencilState->depthBoundsTestEnable == VK_TRUE ||
                 has_dyn_state(VK_DYNAMIC_STATE_DEPTH_BOUNDS_TEST_ENABLE)) &&
                !has_dyn_state(VK_DYNAMIC_STATE_DEPTH_BOUNDS)) {
                const float lo = gp.pDepthStencilState->minDepthBounds;
                const float hi = gp.pDepthStencilState->maxDepthBounds;
                if (!std::isfinite(lo) || !std::isfinite(hi) ||
                    lo < 0.0f || lo > 1.0f || hi < 0.0f || hi > 1.0f || lo > hi) {
                    return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                }
            }
            if (rasterization_active) {
                if (gp.pViewportState == nullptr || gp.pMultisampleState == nullptr) {
                    return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                }
                if (gp.pMultisampleState->alphaToCoverageEnable == VK_TRUE) {
                    bool has_loc0_alpha = false;
                    for (const auto& [st_bit, ep] : stage_eps) {
                        if (st_bit != VK_SHADER_STAGE_FRAGMENT_BIT) {
                            continue;
                        }
                        for (const auto& out_v : ep->interface_vars) {
                            if (!out_v.is_output || out_v.blend_index != 0u || out_v.location != 0u) {
                                continue;
                            }
                            const uint8_t m = (out_v.consumed_locations == 1u)
                                                  ? out_v.last_loc_comp_mask
                                                  : out_v.first_loc_comp_mask;
                            if ((m & (1u << 3u)) != 0u) {
                                has_loc0_alpha = true;
                                break;
                            }
                        }
                        break;
                    }
                    if (!has_loc0_alpha) {
                        return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                    }
                }
                const auto& vp = *gp.pViewportState;
                const bool dyn_vp = has_dyn_state(VK_DYNAMIC_STATE_VIEWPORT);
                const bool dyn_vp_cnt = has_dyn_state(VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT);
                const bool dyn_sc = has_dyn_state(VK_DYNAMIC_STATE_SCISSOR);
                const bool dyn_sc_cnt = has_dyn_state(VK_DYNAMIC_STATE_SCISSOR_WITH_COUNT);
                if (dyn_vp_cnt) {
                    if (vp.viewportCount != 0u || vp.pViewports != nullptr) {
                        return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                    }
                } else {
                    if (vp.viewportCount == 0u ||
                        ((fbits & kVkFeatMultiViewport) == 0ULL && vp.viewportCount != 1u) ||
                        (svc.has_device_limits && vp.viewportCount > svc.device_limits.maxViewports)) {
                        return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                    }
                    if (!dyn_vp) {
                        if (vp.pViewports == nullptr) {
                            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                        }
                        for (uint32_t vi_idx = 0u; vi_idx < vp.viewportCount; ++vi_idx) {
                            const VkViewport& v = vp.pViewports[vi_idx];
                            if (!std::isfinite(v.x) || !std::isfinite(v.y) ||
                                !std::isfinite(v.width) || !std::isfinite(v.height) ||
                                !std::isfinite(v.minDepth) || !std::isfinite(v.maxDepth) ||
                                v.width <= 0.0f ||
                                v.minDepth < 0.0f || v.minDepth > 1.0f ||
                                v.maxDepth < 0.0f || v.maxDepth > 1.0f) {
                                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                            }
                            if (svc.has_device_limits) {
                                const float max_w = static_cast<float>(svc.device_limits.maxViewportDimensions[0]);
                                const float max_h = static_cast<float>(svc.device_limits.maxViewportDimensions[1]);
                                const float bmin = svc.device_limits.viewportBoundsRange[0];
                                const float bmax = svc.device_limits.viewportBoundsRange[1];
                                if (v.width > max_w || std::abs(v.height) > max_h ||
                                    v.x < bmin || v.x > bmax ||
                                    (v.x + v.width) < bmin || (v.x + v.width) > bmax ||
                                    v.y < bmin || v.y > bmax ||
                                    (v.y + v.height) < bmin || (v.y + v.height) > bmax) {
                                    return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                                }
                            }
                        }
                    }
                }
                if (dyn_sc_cnt) {
                    if (vp.scissorCount != 0u || vp.pScissors != nullptr) {
                        return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                    }
                } else {
                    if (vp.scissorCount == 0u ||
                        ((fbits & kVkFeatMultiViewport) == 0ULL && vp.scissorCount != 1u) ||
                        (svc.has_device_limits && vp.scissorCount > svc.device_limits.maxViewports) ||
                        (!dyn_vp_cnt && vp.viewportCount != vp.scissorCount)) {
                        return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                    }
                    if (!dyn_sc) {
                        if (vp.pScissors == nullptr) {
                            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                        }
                        for (uint32_t si_idx = 0u; si_idx < vp.scissorCount; ++si_idx) {
                            const VkRect2D& sc = vp.pScissors[si_idx];
                            if (sc.offset.x < 0 || sc.offset.y < 0 ||
                                static_cast<int64_t>(sc.offset.x) + static_cast<int64_t>(sc.extent.width) >
                                    std::numeric_limits<int32_t>::max() ||
                                static_cast<int64_t>(sc.offset.y) + static_cast<int64_t>(sc.extent.height) >
                                    std::numeric_limits<int32_t>::max()) {
                                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                            }
                        }
                    }
                }
            }

            uint32_t pipe_dyn_view_mask = 0u;
            std::vector<uint32_t> pipe_dyn_color_fmts;
            uint32_t pipe_dyn_depth_fmt = 0u;
            uint32_t pipe_dyn_stencil_fmt = 0u;
            if (has_ren_info != 0u) {
                if (!svc.dynamic_rendering_enabled) {
                    return make_reply(VK_ERROR_FEATURE_NOT_PRESENT, serial);
                }
                uint32_t view_mask = 0u;
                std::vector<uint32_t> color_fmts_u32;
                uint32_t depth_fmt = 0u;
                uint32_t stencil_fmt = 0u;
                if (!reader.read_pod(view_mask) || !reader.read_array(color_fmts_u32, 16u) ||
                    !reader.read_pod(depth_fmt) || !reader.read_pod(stencil_fmt)) {
                    return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                }
                if (rp_id == 0ULL) {
                    if (stage_has_input_attachment_cap) {
                        return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                    }
                    if (view_mask != 0u &&
                        ((svc.host_caps.vk11_feature_bits & kVk11FeatMultiview) == 0ULL ||
                         (view_mask >> 6u) != 0u)) {
                        return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                    }
                    if (svc.has_device_limits && color_fmts_u32.size() > svc.device_limits.maxColorAttachments) {
                        return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                    }
                    auto check_opt_feature = [&](uint32_t fmt, VkFormatFeatureFlags req_bit) noexcept {
                        if (svc.physical_device == VK_NULL_HANDLE ||
                            svc.vk->vkGetPhysicalDeviceFormatProperties == nullptr) {
                            return true;
                        }
                        VkFormatProperties fp{};
                        svc.vk->vkGetPhysicalDeviceFormatProperties(
                            svc.physical_device, static_cast<VkFormat>(fmt), &fp);
                        return (fp.optimalTilingFeatures & req_bit) != 0u;
                    };
                    for (uint32_t cf : color_fmts_u32) {
                        if (cf != static_cast<uint32_t>(VK_FORMAT_UNDEFINED)) {
                            if (!is_valid_core_vk_format(cf) || is_depth_or_stencil_format(cf) ||
                                !check_opt_feature(cf, VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)) {
                                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                            }
                        }
                    }
                    if (depth_fmt != static_cast<uint32_t>(VK_FORMAT_UNDEFINED)) {
                        if (!is_depth_or_stencil_format(depth_fmt) || is_stencil_only_format(depth_fmt) ||
                            !check_opt_feature(depth_fmt, VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT)) {
                            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                        }
                    }
                    if (stencil_fmt != static_cast<uint32_t>(VK_FORMAT_UNDEFINED)) {
                        if ((!is_stencil_only_format(stencil_fmt) &&
                             !is_depth_stencil_combined_format(stencil_fmt)) ||
                            !check_opt_feature(stencil_fmt, VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT)) {
                            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                        }
                    }
                    if (depth_fmt != static_cast<uint32_t>(VK_FORMAT_UNDEFINED) &&
                        stencil_fmt != static_cast<uint32_t>(VK_FORMAT_UNDEFINED) &&
                        depth_fmt != stencil_fmt) {
                        return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                    }
                    if (rasterization_active) {
                        if (!color_fmts_u32.empty() &&
                            (gp.pColorBlendState == nullptr ||
                             gp.pColorBlendState->attachmentCount != static_cast<uint32_t>(color_fmts_u32.size()))) {
                            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                        }
                        if (gp.pColorBlendState != nullptr && gp.pColorBlendState->pAttachments != nullptr) {
                            for (size_t ci_idx = 0u;
                                 ci_idx < color_fmts_u32.size() && ci_idx < gp.pColorBlendState->attachmentCount;
                                 ++ci_idx) {
                                if (color_fmts_u32[ci_idx] != static_cast<uint32_t>(VK_FORMAT_UNDEFINED) &&
                                    gp.pColorBlendState->pAttachments[ci_idx].blendEnable == VK_TRUE &&
                                    !check_opt_feature(
                                        color_fmts_u32[ci_idx], VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT)) {
                                    return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                                }
                            }
                        }
                        if ((depth_fmt != static_cast<uint32_t>(VK_FORMAT_UNDEFINED) ||
                             stencil_fmt != static_cast<uint32_t>(VK_FORMAT_UNDEFINED)) &&
                            gp.pDepthStencilState == nullptr) {
                            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                        }
                        if (svc.has_device_limits) {
                            const uint32_t ms_bit = static_cast<uint32_t>(gp.pMultisampleState->rasterizationSamples);
                            if (!color_fmts_u32.empty() &&
                                (svc.device_limits.framebufferColorSampleCounts & ms_bit) == 0u) {
                                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                            }
                            if (depth_fmt != static_cast<uint32_t>(VK_FORMAT_UNDEFINED) &&
                                (svc.device_limits.framebufferDepthSampleCounts & ms_bit) == 0u) {
                                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                            }
                            if (stencil_fmt != static_cast<uint32_t>(VK_FORMAT_UNDEFINED) &&
                                (svc.device_limits.framebufferStencilSampleCounts & ms_bit) == 0u) {
                                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                            }
                        }
                    }
                }
                auto& fmts = ren_fmts_arena.emplace_back();
                fmts.reserve(color_fmts_u32.size());
                for (uint32_t f : color_fmts_u32) {
                    fmts.push_back(static_cast<VkFormat>(f));
                }
                auto& ren = ren_arena.emplace_back();
                ren.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
                ren.viewMask = view_mask;
                ren.colorAttachmentCount = static_cast<uint32_t>(fmts.size());
                ren.pColorAttachmentFormats = fmts.empty() ? nullptr : fmts.data();
                ren.depthAttachmentFormat = static_cast<VkFormat>(depth_fmt);
                ren.stencilAttachmentFormat = static_cast<VkFormat>(stencil_fmt);
                gp.pNext = &ren;
                if (rp_id == 0ULL) {
                    pipe_dyn_view_mask = view_mask;
                    pipe_dyn_color_fmts = std::move(color_fmts_u32);
                    pipe_dyn_depth_fmt = depth_fmt;
                    pipe_dyn_stencil_fmt = stencil_fmt;
                }
            } else if (rp_id == 0ULL) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }

            if (rp_entry != nullptr && rasterization_active && subpass < rp_entry->subpasses.size()) {
                const auto& spm = rp_entry->subpasses[subpass];
                if (spm.sample_count != 0u &&
                    static_cast<uint32_t>(gp.pMultisampleState->rasterizationSamples) != spm.sample_count) {
                    return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                }
                if (spm.color_attachment_count > 0u &&
                    (gp.pColorBlendState == nullptr ||
                     gp.pColorBlendState->attachmentCount != spm.color_attachment_count)) {
                    return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                }
                if (spm.has_depth_stencil && gp.pDepthStencilState == nullptr) {
                    return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                }
                if (gp.pColorBlendState != nullptr && gp.pColorBlendState->pAttachments != nullptr &&
                    rp_entry->compat_sig && subpass < rp_entry->compat_sig->subpasses.size() &&
                    svc.physical_device != VK_NULL_HANDLE &&
                    svc.vk->vkGetPhysicalDeviceFormatProperties != nullptr) {
                    const auto& sp_colors = rp_entry->compat_sig->subpasses[subpass].colors;
                    for (size_t ci_idx = 0u;
                         ci_idx < sp_colors.size() && ci_idx < gp.pColorBlendState->attachmentCount;
                         ++ci_idx) {
                        const uint32_t att_idx = sp_colors[ci_idx];
                        if (att_idx != VK_ATTACHMENT_UNUSED &&
                            att_idx < rp_entry->attachment_formats.size() &&
                            gp.pColorBlendState->pAttachments[ci_idx].blendEnable == VK_TRUE) {
                            VkFormatProperties fp{};
                            svc.vk->vkGetPhysicalDeviceFormatProperties(
                                svc.physical_device,
                                static_cast<VkFormat>(rp_entry->attachment_formats[att_idx]),
                                &fp);
                            if ((fp.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT) == 0u) {
                                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                            }
                        }
                    }
                }
            }

            uint32_t dyn_mask = 0u;
            for (uint32_t d : dyn_set) {
                dyn_mask |= VulkanResourceTable::dyn_state_bit(d);
            }
            bool uses_blend_consts = false;
            if (gp.pColorBlendState != nullptr && gp.pColorBlendState->pAttachments != nullptr) {
                auto is_const_bf = [](VkBlendFactor bf) noexcept {
                    return bf == VK_BLEND_FACTOR_CONSTANT_COLOR ||
                           bf == VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR ||
                           bf == VK_BLEND_FACTOR_CONSTANT_ALPHA ||
                           bf == VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
                };
                for (uint32_t ai = 0u; ai < gp.pColorBlendState->attachmentCount; ++ai) {
                    const auto& a = gp.pColorBlendState->pAttachments[ai];
                    if (a.blendEnable == VK_TRUE &&
                        (is_const_bf(a.srcColorBlendFactor) || is_const_bf(a.dstColorBlendFactor) ||
                         is_const_bf(a.srcAlphaBlendFactor) || is_const_bf(a.dstAlphaBlendFactor))) {
                        uses_blend_consts = true;
                        break;
                    }
                }
            }
            GfxPipeMeta meta{};
            meta.dynamic_state_mask = dyn_mask;
            meta.static_viewport_count = (gp.pViewportState != nullptr) ? gp.pViewportState->viewportCount : 0u;
            meta.static_scissor_count = (gp.pViewportState != nullptr) ? gp.pViewportState->scissorCount : 0u;
            meta.static_polygon_mode = static_cast<uint32_t>(gp.pRasterizationState->polygonMode);
            meta.static_cull_mode = static_cast<uint32_t>(gp.pRasterizationState->cullMode);
            meta.static_rasterizer_discard = (gp.pRasterizationState->rasterizerDiscardEnable == VK_TRUE);
            meta.static_depth_bias_enable = (gp.pRasterizationState->depthBiasEnable == VK_TRUE);
            meta.static_depth_test_enable =
                (gp.pDepthStencilState != nullptr && gp.pDepthStencilState->depthTestEnable == VK_TRUE);
            meta.static_depth_bounds_test_enable =
                (gp.pDepthStencilState != nullptr && gp.pDepthStencilState->depthBoundsTestEnable == VK_TRUE);
            meta.static_stencil_test_enable =
                (gp.pDepthStencilState != nullptr && gp.pDepthStencilState->stencilTestEnable == VK_TRUE);
            meta.uses_blend_constants = uses_blend_consts;
            meta.has_geom_or_tess = has_tes || has_geom;
            meta.can_emit_point_size = can_emit_point_size;
            meta.uses_dynamic_rendering = (rp_id == 0ULL);
            meta.render_pass_subpass = (rp_entry != nullptr) ? subpass : 0u;
            meta.render_pass_compat_sig = (rp_entry != nullptr) ? rp_entry->compat_sig : nullptr;
            meta.rasterization_samples =
                (gp.pMultisampleState != nullptr)
                    ? static_cast<uint32_t>(gp.pMultisampleState->rasterizationSamples)
                    : 1u;
            meta.dyn_rendering_view_mask = pipe_dyn_view_mask;
            meta.dyn_rendering_color_formats = std::move(pipe_dyn_color_fmts);
            meta.dyn_rendering_depth_format = pipe_dyn_depth_fmt;
            meta.dyn_rendering_stencil_format = pipe_dyn_stencil_fmt;
            meta.vertex_binding_min_stride = std::move(vb_min_stride);

            batch_flags.push_back(flags);
            batch_topologies.push_back(static_cast<uint32_t>(gp.pInputAssemblyState->topology));
            batch_restarts.push_back(gp.pInputAssemblyState->primitiveRestartEnable == VK_TRUE);
            batch_dyn_topos.push_back(has_dyn_state(VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY));
            batch_dyn_restarts.push_back(has_dyn_state(VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE));
            batch_meta.push_back(std::move(meta));
            batch_layout_defs.push_back(layout->def);
            batch_used_sets.push_back(std::move(pipe_used_sets));
            batch_used_bindings.push_back(std::move(pipe_used_bindings));
            gp.basePipelineHandle = base_pipe;
            gp.basePipelineIndex = base_idx;
            cis.push_back(gp);
        }
        if (!reader.at_end()) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }

        std::vector<VkPipeline> pipes(count, VK_NULL_HANDLE);
        const VkResult res = svc.vk->vkCreateGraphicsPipelines(
            svc.device, svc.pipeline_cache, count, cis.data(), nullptr, pipes.data());
        const bool partial = (res == VK_PIPELINE_COMPILE_REQUIRED);
        if (res != VK_SUCCESS && !partial) {
            for (VkPipeline p : pipes) {
                if (p != VK_NULL_HANDLE) {
                    svc.vk->vkDestroyPipeline(svc.device, p, nullptr);
                }
            }
            return make_reply(res, serial);
        }
        std::vector<uint64_t> ids(count, 0ULL);
        uint64_t compiled_now = 0ULL;
        for (uint32_t idx = 0u; idx < count; ++idx) {
            const VkPipeline p = pipes[idx];
            if (p == VK_NULL_HANDLE) {
                if (!partial) {
                    for (uint32_t j = 0u; j < idx; ++j) {
                        if (ids[j] != 0ULL) {
                            if (auto* pe = table.find_pipeline(ids[j])) {
                                svc.vk->vkDestroyPipeline(svc.device, pe->handle, nullptr);
                                table.track_live_handle(-1);
                            }
                            (void)table.erase_pipeline(ids[j]);
                        }
                    }
                    for (uint32_t j = idx + 1u; j < count; ++j) {
                        if (pipes[j] != VK_NULL_HANDLE) {
                            svc.vk->vkDestroyPipeline(svc.device, pipes[j], nullptr);
                        }
                    }
                    return make_reply(VK_ERROR_OUT_OF_DEVICE_MEMORY, serial);
                }
                continue;
            }
            ++compiled_now;
            ids[idx] = table.add_pipeline(allocation, VulkanResourceTable::PipelineEntry{
                .handle = p,
                .bind_point = static_cast<uint32_t>(VK_PIPELINE_BIND_POINT_GRAPHICS),
                .allows_derivatives = (batch_flags[idx] & VK_PIPELINE_CREATE_ALLOW_DERIVATIVES_BIT) != 0u,
                .primitive_topology = batch_topologies[idx],
                .primitive_restart_enable = batch_restarts[idx],
                .dyn_primitive_topology = batch_dyn_topos[idx],
                .dyn_primitive_restart = batch_dyn_restarts[idx],
                .dynamic_state_mask = batch_meta[idx].dynamic_state_mask,
                .static_viewport_count = batch_meta[idx].static_viewport_count,
                .static_scissor_count = batch_meta[idx].static_scissor_count,
                .static_polygon_mode = batch_meta[idx].static_polygon_mode,
                .static_cull_mode = batch_meta[idx].static_cull_mode,
                .static_rasterizer_discard = batch_meta[idx].static_rasterizer_discard,
                .static_depth_bias_enable = batch_meta[idx].static_depth_bias_enable,
                .static_depth_test_enable = batch_meta[idx].static_depth_test_enable,
                .static_depth_bounds_test_enable = batch_meta[idx].static_depth_bounds_test_enable,
                .static_stencil_test_enable = batch_meta[idx].static_stencil_test_enable,
                .uses_blend_constants = batch_meta[idx].uses_blend_constants,
                .has_geom_or_tess = batch_meta[idx].has_geom_or_tess,
                .can_emit_point_size = batch_meta[idx].can_emit_point_size,
                .uses_dynamic_rendering = batch_meta[idx].uses_dynamic_rendering,
                .render_pass_subpass = batch_meta[idx].render_pass_subpass,
                .render_pass_compat_sig = std::move(batch_meta[idx].render_pass_compat_sig),
                .rasterization_samples = batch_meta[idx].rasterization_samples,
                .dyn_rendering_view_mask = batch_meta[idx].dyn_rendering_view_mask,
                .dyn_rendering_color_formats = std::move(batch_meta[idx].dyn_rendering_color_formats),
                .dyn_rendering_depth_format = batch_meta[idx].dyn_rendering_depth_format,
                .dyn_rendering_stencil_format = batch_meta[idx].dyn_rendering_stencil_format,
                .vertex_bindings_needed = std::move(batch_vb_needed[idx]),
                .vertex_binding_min_stride = std::move(batch_meta[idx].vertex_binding_min_stride),
                .layout_def = std::move(batch_layout_defs[idx]),
                .used_descriptor_sets = std::move(batch_used_sets[idx]),
                .used_bindings = std::move(batch_used_bindings[idx]),
            });
        }
        if (compiled_now > 0ULL) {
            if (svc.async_pipeline_compiles != nullptr) {
                svc.async_pipeline_compiles->fetch_add(compiled_now, std::memory_order_relaxed);
            }
            if (svc.on_pipelines_compiled) {
                svc.on_pipelines_compiled(compiled_now);
            }
        }
        VkWireWriter rw;
        (void)rw.write_array<uint64_t>(ids);
        return rw.finish_reply(static_cast<int32_t>(res), serial);
    }

    std::vector<uint8_t> handle_create_command_pool(VkWireReader& reader, uint64_t serial) {
        uint32_t flags = 0u;
        uint32_t qf_idx = 0u;
        if (!reader.read_pod(flags) || !reader.read_pod(qf_idx) || !reader.at_end()) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }
        if (qf_idx != 0u ||
            (flags & ~(VK_COMMAND_POOL_CREATE_TRANSIENT_BIT |
                       VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT)) != 0u) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }
        if (!table.can_allocate_command_pool()) {
            return make_reply(VK_ERROR_OUT_OF_DEVICE_MEMORY, serial);
        }
        VulkanHandleReservation allocation(table.live_counters(), 1u);
        if (!allocation) {
            return make_reply(VK_ERROR_OUT_OF_DEVICE_MEMORY, serial);
        }
        const auto& svc = table.services();
        VkCommandPoolCreateInfo ci{};
        ci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        ci.flags = static_cast<VkCommandPoolCreateFlags>(flags);
        ci.queueFamilyIndex = svc.graphics_queue_family;
        VkCommandPool pool = VK_NULL_HANDLE;
        const VkResult res = svc.vk->vkCreateCommandPool(svc.device, &ci, nullptr, &pool);
        if (res != VK_SUCCESS || pool == VK_NULL_HANDLE) {
            return make_reply((res != VK_SUCCESS) ? res : VK_ERROR_OUT_OF_DEVICE_MEMORY, serial);
        }
        const uint64_t id = table.add_command_pool(allocation, VulkanResourceTable::CommandPoolEntry{
            .handle = pool,
            .flags = flags,
        });
        VkWireWriter rw;
        (void)rw.write_pod(id);
        return rw.finish_reply(VK_SUCCESS, serial);
    }

    VkResult handle_destroy_command_pool(VkWireReader& reader, std::unique_lock<std::mutex>& table_lock) {
        uint64_t pool_id = 0ULL;
        if (!reader.read_pod(pool_id) || !reader.at_end()) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        if (pool_id == 0ULL) {
            return VK_SUCCESS;
        }
        auto* pool = table.find_command_pool(pool_id);
        if (pool == nullptr) {
            return VK_ERROR_UNKNOWN;
        }
        const uint64_t last_use = table.max_command_pool_last_use_serial(pool_id);
        if (last_use > table.completed_serial()) {
            const VkResult wr = table.wait_for_serial_unlocked(table_lock, last_use);
            if (wr != VK_SUCCESS) {
                return wr;
            }
            pool = table.find_command_pool(pool_id);
            if (pool == nullptr) {
                return VK_ERROR_UNKNOWN;
            }
        }
        const auto& svc = table.services();
        if (pool->handle != VK_NULL_HANDLE && svc.vk->vkDestroyCommandPool != nullptr) {
            svc.vk->vkDestroyCommandPool(svc.device, pool->handle, nullptr);
            pool->handle = VK_NULL_HANDLE;
            table.track_live_handle(-1);
        }
        (void)table.erase_command_buffers_for_pool(pool_id);
        (void)table.erase_command_pool(pool_id);
        return VK_SUCCESS;
    }

    VkResult handle_reset_command_pool(VkWireReader& reader, std::unique_lock<std::mutex>& table_lock) {
        uint64_t pool_id = 0ULL;
        uint32_t flags = 0u;
        if (!reader.read_pod(pool_id) || !reader.read_pod(flags) || !reader.at_end() ||
            (flags & ~static_cast<uint32_t>(VK_COMMAND_POOL_RESET_RELEASE_RESOURCES_BIT)) != 0u) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        const auto* pool = table.find_command_pool(pool_id);
        if (pool == nullptr || pool->handle == VK_NULL_HANDLE) {
            return VK_ERROR_UNKNOWN;
        }
        const uint64_t last_use = table.max_command_pool_last_use_serial(pool_id);
        if (last_use > table.completed_serial()) {
            const VkResult wr = table.wait_for_serial_unlocked(table_lock, last_use);
            if (wr != VK_SUCCESS) {
                return wr;
            }
            pool = table.find_command_pool(pool_id);
            if (pool == nullptr || pool->handle == VK_NULL_HANDLE) {
                return VK_ERROR_UNKNOWN;
            }
        }
        table.clear_command_buffers_for_pool(pool_id);
        const auto& svc = table.services();
        return svc.vk->vkResetCommandPool(
            svc.device, pool->handle, static_cast<VkCommandPoolResetFlags>(flags));
    }

    std::vector<uint8_t> handle_allocate_command_buffers(VkWireReader& reader, uint64_t serial) {
        uint64_t pool_id = 0ULL;
        uint32_t level = 0u;
        uint32_t count = 0u;
        if (!reader.read_pod(pool_id) || !reader.read_pod(level) || !reader.read_pod(count) ||
            !reader.at_end() ||
            (level != static_cast<uint32_t>(VK_COMMAND_BUFFER_LEVEL_PRIMARY) &&
             level != static_cast<uint32_t>(VK_COMMAND_BUFFER_LEVEL_SECONDARY)) ||
            count == 0u || count > 1024u) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }
        const auto* pool = table.find_command_pool(pool_id);
        if (pool == nullptr || pool->handle == VK_NULL_HANDLE) {
            return make_reply(VK_ERROR_UNKNOWN, serial);
        }
        if (!table.can_allocate_command_buffer(count)) {
            return make_reply(VK_ERROR_OUT_OF_DEVICE_MEMORY, serial);
        }
        VulkanHandleReservation allocation(table.live_counters(), count);
        if (!allocation) {
            return make_reply(VK_ERROR_OUT_OF_DEVICE_MEMORY, serial);
        }
        const auto& svc = table.services();
        VkCommandBufferAllocateInfo ai{};
        ai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        ai.commandPool = pool->handle;
        ai.level = static_cast<VkCommandBufferLevel>(level);
        ai.commandBufferCount = count;
        std::vector<VkCommandBuffer> cbs(count, VK_NULL_HANDLE);
        const VkResult res = svc.vk->vkAllocateCommandBuffers(svc.device, &ai, cbs.data());
        if (res != VK_SUCCESS) {
            return make_reply(res, serial);
        }
        std::vector<uint64_t> ids;
        ids.reserve(count);
        for (VkCommandBuffer cb : cbs) {
            VulkanResourceTable::CommandBufferEntry cb_entry{};
            cb_entry.handle = cb;
            cb_entry.pool_id = pool_id;
            cb_entry.level = level;
            ids.push_back(table.add_command_buffer(allocation, std::move(cb_entry)));
        }
        VkWireWriter rw;
        (void)rw.write_array<uint64_t>(ids);
        return rw.finish_reply(VK_SUCCESS, serial);
    }

    VkResult handle_free_command_buffers(VkWireReader& reader, std::unique_lock<std::mutex>& table_lock) {
        uint64_t pool_id = 0ULL;
        std::vector<uint64_t> cb_ids;
        if (!reader.read_pod(pool_id) || !reader.read_array(cb_ids, 1024u) || !reader.at_end()) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        for (int attempt = 0; attempt < 2; ++attempt) {
            const auto* pool = table.find_command_pool(pool_id);
            if (pool == nullptr || pool->handle == VK_NULL_HANDLE) {
                return VK_ERROR_UNKNOWN;
            }
            std::vector<VkCommandBuffer> vk_cbs;
            std::vector<uint64_t> valid_ids;
            std::unordered_set<uint64_t> seen;
            uint64_t max_last_use = 0ULL;
            vk_cbs.reserve(cb_ids.size());
            valid_ids.reserve(cb_ids.size());
            for (uint64_t id : cb_ids) {
                if (id == 0ULL) {
                    continue;
                }
                if (!seen.insert(id).second) {
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
                const auto* entry = table.find_command_buffer(id);
                if (entry == nullptr || entry->handle == VK_NULL_HANDLE || entry->pool_id != pool_id) {
                    return VK_ERROR_UNKNOWN;
                }
                if (entry->last_use_serial > max_last_use) {
                    max_last_use = entry->last_use_serial;
                }
                vk_cbs.push_back(entry->handle);
                valid_ids.push_back(id);
            }
            if (vk_cbs.empty()) {
                return VK_SUCCESS;
            }
            if (max_last_use > table.completed_serial()) {
                const VkResult wr = table.wait_for_serial_unlocked(table_lock, max_last_use);
                if (wr != VK_SUCCESS) {
                    return wr;
                }
                continue;
            }
            const auto& svc = table.services();
            svc.vk->vkFreeCommandBuffers(
                svc.device, pool->handle, static_cast<uint32_t>(vk_cbs.size()), vk_cbs.data());
            for (uint64_t id : valid_ids) {
                table.invalidate_primary_cbs_referencing(id);
                (void)table.erase_command_buffer(id);
            }
            table.track_live_handle(-static_cast<int32_t>(valid_ids.size()));
            return VK_SUCCESS;
        }
        return VK_ERROR_DEVICE_LOST;
    }

    VkResult handle_reset_command_buffer(VkWireReader& reader, std::unique_lock<std::mutex>& table_lock) {
        uint64_t cb_id = 0ULL;
        uint32_t flags = 0u;
        if (!reader.read_pod(cb_id) || !reader.read_pod(flags) || !reader.at_end() ||
            (flags & ~static_cast<uint32_t>(VK_COMMAND_BUFFER_RESET_RELEASE_RESOURCES_BIT)) != 0u) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        auto* cb = table.find_command_buffer(cb_id);
        if (cb == nullptr || cb->handle == VK_NULL_HANDLE) {
            return VK_ERROR_UNKNOWN;
        }
        const auto* pool = table.find_command_pool(cb->pool_id);
        if (pool == nullptr || pool->handle == VK_NULL_HANDLE) {
            return VK_ERROR_UNKNOWN;
        }
        if ((pool->flags & VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT) == 0u) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        if (cb->last_use_serial > table.completed_serial()) {
            const VkResult wr = table.wait_for_serial_unlocked(table_lock, cb->last_use_serial);
            if (wr != VK_SUCCESS) {
                return wr;
            }
            cb = table.find_command_buffer(cb_id);
            if (cb == nullptr || cb->handle == VK_NULL_HANDLE) {
                return VK_ERROR_UNKNOWN;
            }
            pool = table.find_command_pool(cb->pool_id);
            if (pool == nullptr || pool->handle == VK_NULL_HANDLE) {
                return VK_ERROR_UNKNOWN;
            }
        }
        const auto& svc = table.services();
        if (svc.vk->vkResetCommandBuffer == nullptr) {
            return VK_ERROR_EXTENSION_NOT_PRESENT;
        }
        ++cb->record_epoch;
        table.invalidate_primary_cbs_referencing(cb_id);
        cb->clear_recorded_metadata();
        cb->begun_since_reset = false;
        return svc.vk->vkResetCommandBuffer(cb->handle, static_cast<VkCommandBufferResetFlags>(flags));
    }

    std::vector<uint8_t> handle_create_fence(VkWireReader& reader, uint64_t serial) {
        uint32_t flags = 0u;
        if (!reader.read_pod(flags) || !reader.at_end() ||
            (flags & ~static_cast<uint32_t>(VK_FENCE_CREATE_SIGNALED_BIT)) != 0u) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }
        if (!table.can_allocate_fence()) {
            return make_reply(VK_ERROR_OUT_OF_DEVICE_MEMORY, serial);
        }
        VulkanHandleReservation allocation(table.live_counters(), 1u);
        if (!allocation) {
            return make_reply(VK_ERROR_OUT_OF_DEVICE_MEMORY, serial);
        }
        const auto& svc = table.services();
        VkFenceCreateInfo ci{};
        ci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        ci.flags = static_cast<VkFenceCreateFlags>(flags);
        VkFence fence = VK_NULL_HANDLE;
        const VkResult res = svc.vk->vkCreateFence(svc.device, &ci, nullptr, &fence);
        if (res != VK_SUCCESS || fence == VK_NULL_HANDLE) {
            return make_reply((res != VK_SUCCESS) ? res : VK_ERROR_OUT_OF_DEVICE_MEMORY, serial);
        }
        const uint64_t id = table.add_fence(
            allocation,
            VulkanResourceTable::FenceEntry{
                .handle = fence,
                .submitted = false,
                .signaled = (flags & static_cast<uint32_t>(VK_FENCE_CREATE_SIGNALED_BIT)) != 0u,
            });
        VkWireWriter rw;
        (void)rw.write_pod(id);
        return rw.finish_reply(VK_SUCCESS, serial);
    }

    VkResult handle_reset_fences(VkWireReader& reader, std::unique_lock<std::mutex>& table_lock) {
        std::vector<uint64_t> fence_ids;
        if (!reader.read_array(fence_ids, 1024u) || !reader.at_end() || fence_ids.empty()) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        for (int attempt = 0; attempt < 2; ++attempt) {
            std::vector<VkFence> fences;
            std::vector<VulkanResourceTable::FenceEntry*> entries;
            std::unordered_set<uint64_t> seen;
            uint64_t max_last_use = 0ULL;
            fences.reserve(fence_ids.size());
            entries.reserve(fence_ids.size());
            for (uint64_t id : fence_ids) {
                if (!seen.insert(id).second) {
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
                auto* f = table.find_fence(id);
                if (f == nullptr || f->handle == VK_NULL_HANDLE) {
                    return VK_ERROR_UNKNOWN;
                }
                if (f->last_use_serial > max_last_use) {
                    max_last_use = f->last_use_serial;
                }
                fences.push_back(f->handle);
                entries.push_back(f);
            }
            if (max_last_use > table.completed_serial()) {
                const VkResult wr = table.wait_for_serial_unlocked(table_lock, max_last_use);
                if (wr != VK_SUCCESS) {
                    return wr;
                }
                continue;
            }
            const auto& svc = table.services();
            const VkResult res =
                svc.vk->vkResetFences(svc.device, static_cast<uint32_t>(fences.size()), fences.data());
            if (res == VK_SUCCESS) {
                for (auto* f : entries) {
                    f->submitted = false;
                    f->signaled = false;
                }
            }
            return res;
        }
        return VK_ERROR_DEVICE_LOST;
    }

    VkResult handle_get_fence_status(VkWireReader& reader) {
        uint64_t fence_id = 0ULL;
        if (!reader.read_pod(fence_id) || !reader.at_end()) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        auto* f = table.find_fence(fence_id);
        if (f == nullptr || f->handle == VK_NULL_HANDLE) {
            return VK_ERROR_UNKNOWN;
        }
        const auto& svc = table.services();
        const VkResult res = svc.vk->vkGetFenceStatus(svc.device, f->handle);
        if (res == VK_SUCCESS) {
            f->submitted = false;
        }
        return res;
    }

    VkResult handle_wait_for_fences(VkWireReader& reader) {
        std::vector<uint64_t> fence_ids;
        uint32_t wait_all = 1u;
        uint64_t timeout_ns = 0ULL;
        if (!reader.read_array(fence_ids, 1024u) || !reader.read_pod(wait_all) ||
            !reader.read_pod(timeout_ns) || !reader.at_end() || fence_ids.empty()) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        std::vector<VkFence> fences;
        std::vector<VulkanResourceTable::FenceEntry*> entries;
        fences.reserve(fence_ids.size());
        entries.reserve(fence_ids.size());
        for (uint64_t id : fence_ids) {
            auto* f = table.find_fence(id);
            if (f == nullptr || f->handle == VK_NULL_HANDLE) {
                return VK_ERROR_UNKNOWN;
            }
            fences.push_back(f->handle);
            entries.push_back(f);
        }
        const auto& svc = table.services();
        const VkBool32 all_flag = (wait_all != 0u) ? VK_TRUE : VK_FALSE;
        const VkResult res = wait_with_abort_slices(timeout_ns, table, [&](uint64_t slice_ns) {
            return svc.vk->vkWaitForFences(
                svc.device, static_cast<uint32_t>(fences.size()), fences.data(), all_flag, slice_ns);
        });
        if (res == VK_SUCCESS && all_flag == VK_TRUE) {
            for (auto* f : entries) {
                f->submitted = false;
            }
        }
        return res;
    }

    std::vector<uint8_t> handle_create_semaphore(VkWireReader& reader, uint64_t serial) {
        uint32_t flags = 0u;
        uint32_t sem_type = 0u;
        uint64_t init_val = 0ULL;
        if (!reader.read_pod(flags) || !reader.read_pod(sem_type) ||
            !reader.read_pod(init_val) || !reader.at_end() || flags != 0u ||
            (sem_type != static_cast<uint32_t>(VK_SEMAPHORE_TYPE_BINARY) &&
             sem_type != static_cast<uint32_t>(VK_SEMAPHORE_TYPE_TIMELINE))) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }
        const auto& svc = table.services();
        const bool is_timeline = (sem_type == static_cast<uint32_t>(VK_SEMAPHORE_TYPE_TIMELINE));
        if (is_timeline && !svc.timeline_semaphore_enabled) {
            return make_reply(VK_ERROR_FEATURE_NOT_PRESENT, serial);
        }
        if (!table.can_allocate_semaphore()) {
            return make_reply(VK_ERROR_OUT_OF_DEVICE_MEMORY, serial);
        }
        VulkanHandleReservation allocation(table.live_counters(), 1u);
        if (!allocation) {
            return make_reply(VK_ERROR_OUT_OF_DEVICE_MEMORY, serial);
        }
        VkSemaphoreTypeCreateInfo type_ci{};
        type_ci.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO;
        type_ci.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
        type_ci.initialValue = init_val;

        VkSemaphoreCreateInfo ci{};
        ci.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        ci.pNext = is_timeline ? &type_ci : nullptr;
        ci.flags = static_cast<VkSemaphoreCreateFlags>(flags);

        VkSemaphore sem = VK_NULL_HANDLE;
        const VkResult res = svc.vk->vkCreateSemaphore(svc.device, &ci, nullptr, &sem);
        if (res != VK_SUCCESS || sem == VK_NULL_HANDLE) {
            return make_reply((res != VK_SUCCESS) ? res : VK_ERROR_OUT_OF_DEVICE_MEMORY, serial);
        }
        const uint64_t id = table.add_semaphore(allocation, VulkanResourceTable::SemaphoreEntry{
            .handle = sem,
            .is_timeline = is_timeline,
            .binary_signal_pending = false,
            .timeline_promised = is_timeline ? init_val : 0ULL,
        });
        VkWireWriter rw;
        (void)rw.write_pod(id);
        return rw.finish_reply(VK_SUCCESS, serial);
    }

    std::vector<uint8_t> handle_get_semaphore_counter_value(VkWireReader& reader, uint64_t serial) {
        uint64_t sem_id = 0ULL;
        if (!reader.read_pod(sem_id) || !reader.at_end()) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }
        const auto* sem = table.find_semaphore(sem_id);
        if (sem == nullptr || sem->handle == VK_NULL_HANDLE) {
            return make_reply(VK_ERROR_UNKNOWN, serial);
        }
        const auto& svc = table.services();
        auto fn = (svc.vk->vkGetSemaphoreCounterValue != nullptr)
                      ? svc.vk->vkGetSemaphoreCounterValue
                      : svc.vk->vkGetSemaphoreCounterValueKHR;
        if (fn == nullptr || !sem->is_timeline) {
            return make_reply(VK_ERROR_EXTENSION_NOT_PRESENT, serial);
        }
        uint64_t val = 0ULL;
        const VkResult res = fn(svc.device, sem->handle, &val);
        if (res != VK_SUCCESS) {
            return make_reply(res, serial);
        }
        VkWireWriter rw;
        (void)rw.write_pod(val);
        return rw.finish_reply(VK_SUCCESS, serial);
    }

    VkResult handle_wait_semaphores(VkWireReader& reader) {
        uint32_t flags = 0u;
        std::vector<uint64_t> sem_ids;
        std::vector<uint64_t> values;
        uint64_t timeout_ns = 0ULL;
        if (!reader.read_pod(flags) || !reader.read_array(sem_ids, 1024u) ||
            !reader.read_array(values, 1024u) || !reader.read_pod(timeout_ns) ||
            !reader.at_end() ||
            (flags & ~static_cast<uint32_t>(VK_SEMAPHORE_WAIT_ANY_BIT)) != 0u ||
            sem_ids.empty() || sem_ids.size() != values.size()) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        const auto& svc = table.services();
        auto fn = (svc.vk->vkWaitSemaphores != nullptr)
                      ? svc.vk->vkWaitSemaphores
                      : svc.vk->vkWaitSemaphoresKHR;
        if (fn == nullptr) {
            return VK_ERROR_EXTENSION_NOT_PRESENT;
        }
        std::vector<VkSemaphore> sems;
        sems.reserve(sem_ids.size());
        for (uint64_t id : sem_ids) {
            const auto* s = table.find_semaphore(id);
            if (s == nullptr || s->handle == VK_NULL_HANDLE) {
                return VK_ERROR_UNKNOWN;
            }
            if (!s->is_timeline) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            sems.push_back(s->handle);
        }
        VkSemaphoreWaitInfo wi{};
        wi.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO;
        wi.flags = static_cast<VkSemaphoreWaitFlags>(flags);
        wi.semaphoreCount = static_cast<uint32_t>(sems.size());
        wi.pSemaphores = sems.data();
        wi.pValues = values.data();
        return wait_with_abort_slices(timeout_ns, table, [&](uint64_t slice_ns) {
            return fn(svc.device, &wi, slice_ns);
        });
    }

    VkResult handle_signal_semaphore(VkWireReader& reader, std::unique_lock<std::mutex>& table_lock) {
        uint64_t sem_id = 0ULL;
        uint64_t value = 0ULL;
        if (!reader.read_pod(sem_id) || !reader.read_pod(value) || !reader.at_end()) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        const auto& svc = table.services();
        auto fn = (svc.vk->vkSignalSemaphore != nullptr)
                      ? svc.vk->vkSignalSemaphore
                      : svc.vk->vkSignalSemaphoreKHR;
        for (int attempt = 0; attempt < 2; ++attempt) {
            auto* sem = table.find_semaphore(sem_id);
            if (sem == nullptr || sem->handle == VK_NULL_HANDLE) {
                return VK_ERROR_UNKNOWN;
            }
            if (fn == nullptr || !sem->is_timeline) {
                return VK_ERROR_EXTENSION_NOT_PRESENT;
            }
            if (value <= sem->timeline_promised) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            if (sem->last_use_serial > table.completed_serial()) {
                // Drain any in-flight GPU signal on this timeline semaphore so host-side
                // vkSignalSemaphore cannot overtake a pending lower queue signal (VUID-03259).
                const VkResult wr = table.wait_for_serial_unlocked(table_lock, sem->last_use_serial);
                if (wr != VK_SUCCESS) {
                    return wr;
                }
                continue;
            }
            VkSemaphoreSignalInfo si{};
            si.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO;
            si.semaphore = sem->handle;
            si.value = value;
            const VkResult res = fn(svc.device, &si);
            if (res != VK_SUCCESS) {
                return res;
            }
            sem->timeline_promised = value;
            return drain_parked_submits(table, table_lock);
        }
        return VK_ERROR_DEVICE_LOST;
    }

    std::vector<uint8_t> handle_create_event(VkWireReader& reader, uint64_t serial) {
        uint32_t flags = 0u;
        if (!reader.read_pod(flags) || !reader.at_end() || flags != 0u) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }
        if (!table.can_allocate_event()) {
            return make_reply(VK_ERROR_OUT_OF_DEVICE_MEMORY, serial);
        }
        VulkanHandleReservation allocation(table.live_counters(), 1u);
        if (!allocation) {
            return make_reply(VK_ERROR_OUT_OF_DEVICE_MEMORY, serial);
        }
        const auto& svc = table.services();
        VkEventCreateInfo ci{};
        ci.sType = VK_STRUCTURE_TYPE_EVENT_CREATE_INFO;
        ci.flags = static_cast<VkEventCreateFlags>(flags);
        VkEvent ev = VK_NULL_HANDLE;
        const VkResult res = svc.vk->vkCreateEvent(svc.device, &ci, nullptr, &ev);
        if (res != VK_SUCCESS || ev == VK_NULL_HANDLE) {
            return make_reply((res != VK_SUCCESS) ? res : VK_ERROR_OUT_OF_DEVICE_MEMORY, serial);
        }
        VulkanResourceTable::EventEntry ev_entry{};
        ev_entry.handle = ev;
        const uint64_t id = table.add_event(allocation, std::move(ev_entry));
        VkWireWriter rw;
        (void)rw.write_pod(id);
        return rw.finish_reply(VK_SUCCESS, serial);
    }

    template <typename Fn>
    VkResult handle_event_op(
        VkWireReader& reader,
        std::unique_lock<std::mutex>& table_lock,
        Fn fn,
        bool sets_host_signal,
        bool resets_signal) {
        uint64_t ev_id = 0ULL;
        if (!reader.read_pod(ev_id) || !reader.at_end()) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        if (fn == nullptr) {
            return VK_ERROR_EXTENSION_NOT_PRESENT;
        }
        for (int attempt = 0; attempt < 8; ++attempt) {
            auto* ev = table.find_event(ev_id);
            if (ev == nullptr || ev->handle == VK_NULL_HANDLE) {
                return VK_ERROR_UNKNOWN;
            }
            if ((sets_host_signal || resets_signal) && ev->last_use_serial > table.completed_serial()) {
                // Drain in-flight GPU work referencing this event before host vkSetEvent /
                // vkResetEvent (VUID-vkSetEvent-event-09543 / VUID-vkResetEvent-event-03821).
                const VkResult wr = table.wait_for_serial_unlocked(table_lock, ev->last_use_serial);
                if (wr != VK_SUCCESS) {
                    return wr;
                }
                continue;
            }
            const VkResult res = fn(table.services().device, ev->handle);
            if (res == VK_SUCCESS) {
                if (sets_host_signal) {
                    ev->signal_state = VulkanResourceTable::EventSignalState{
                        .kind = VulkanResourceTable::EventSignalKind::HostSet,
                        .v1_stage_mask = 0u,
                        .v2_dep_canonical = {},
                    };
                } else if (resets_signal) {
                    ev->signal_state = VulkanResourceTable::EventSignalState{};
                }
            }
            return res;
        }
        return VK_ERROR_DEVICE_LOST;
    }

    std::vector<uint8_t> handle_create_query_pool(VkWireReader& reader, uint64_t serial) {
        uint32_t flags = 0u;
        uint32_t query_type = 0u;
        uint32_t query_count = 0u;
        uint32_t pipeline_stats = 0u;
        if (!reader.read_pod(flags) || !reader.read_pod(query_type) ||
            !reader.read_pod(query_count) || !reader.read_pod(pipeline_stats) ||
            !reader.at_end() || flags != 0u || query_count == 0u || query_count > kMaxQueryPoolQueries ||
            (query_type != static_cast<uint32_t>(VK_QUERY_TYPE_OCCLUSION) &&
             query_type != static_cast<uint32_t>(VK_QUERY_TYPE_PIPELINE_STATISTICS) &&
             query_type != static_cast<uint32_t>(VK_QUERY_TYPE_TIMESTAMP))) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }
        const auto& svc = table.services();
        uint32_t result_count_per_query = 1u;
        if (query_type == static_cast<uint32_t>(VK_QUERY_TYPE_PIPELINE_STATISTICS)) {
            if (svc.physical_device != VK_NULL_HANDLE &&
                (svc.host_caps.feature_bits & kVkFeatPipelineStatisticsQuery) == 0ULL) {
                return make_reply(VK_ERROR_FEATURE_NOT_PRESENT, serial);
            }
            if (pipeline_stats == 0u || (pipeline_stats & ~0x7FFu) != 0u) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
            result_count_per_query = static_cast<uint32_t>(std::popcount(pipeline_stats));
        }
        if (!table.can_allocate_query_pool()) {
            return make_reply(VK_ERROR_OUT_OF_DEVICE_MEMORY, serial);
        }
        VulkanHandleReservation allocation(table.live_counters(), 1u);
        if (!allocation) {
            return make_reply(VK_ERROR_OUT_OF_DEVICE_MEMORY, serial);
        }
        VkQueryPoolCreateInfo ci{};
        ci.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
        ci.flags = static_cast<VkQueryPoolCreateFlags>(flags);
        ci.queryType = static_cast<VkQueryType>(query_type);
        ci.queryCount = query_count;
        ci.pipelineStatistics = static_cast<VkQueryPipelineStatisticFlags>(pipeline_stats);
        VkQueryPool qp = VK_NULL_HANDLE;
        const VkResult res = svc.vk->vkCreateQueryPool(svc.device, &ci, nullptr, &qp);
        if (res != VK_SUCCESS || qp == VK_NULL_HANDLE) {
            return make_reply((res != VK_SUCCESS) ? res : VK_ERROR_OUT_OF_DEVICE_MEMORY, serial);
        }
        const uint64_t id = table.add_query_pool(allocation, VulkanResourceTable::QueryPoolEntry{
            .handle = qp,
            .query_type = query_type,
            .query_count = query_count,
            .result_count_per_query = result_count_per_query,
            .written_queries = std::vector<uint8_t>(query_count, 0u),
            .last_use_serial = 0ULL,
        });
        VkWireWriter rw;
        (void)rw.write_pod(id);
        return rw.finish_reply(VK_SUCCESS, serial);
    }

    std::vector<uint8_t> handle_get_query_pool_results(
        VkWireReader& reader,
        std::unique_lock<std::mutex>& table_lock,
        uint64_t serial) {
        uint64_t qp_id = 0ULL;
        uint32_t first_query = 0u;
        uint32_t query_count = 0u;
        uint64_t data_size = 0ULL;
        uint64_t stride = 0ULL;
        uint32_t flags = 0u;
        if (!reader.read_pod(qp_id) || !reader.read_pod(first_query) ||
            !reader.read_pod(query_count) || !reader.read_pod(data_size) ||
            !reader.read_pod(stride) || !reader.read_pod(flags) || !reader.at_end()) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }
        const auto* qp = table.find_query_pool(qp_id);
        if (qp == nullptr || qp->handle == VK_NULL_HANDLE) {
            return make_reply(VK_ERROR_UNKNOWN, serial);
        }
        constexpr uint32_t kAllowedQueryResultFlags =
            VK_QUERY_RESULT_64_BIT |
            VK_QUERY_RESULT_WAIT_BIT |
            VK_QUERY_RESULT_WITH_AVAILABILITY_BIT |
            VK_QUERY_RESULT_PARTIAL_BIT;
        if ((flags & ~kAllowedQueryResultFlags) != 0u ||
            (qp->query_type == static_cast<uint32_t>(VK_QUERY_TYPE_TIMESTAMP) &&
             (flags & static_cast<uint32_t>(VK_QUERY_RESULT_PARTIAL_BIT)) != 0u)) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }
        if (first_query >= qp->query_count || query_count > qp->query_count - first_query ||
            data_size == 0ULL ||
            data_size > static_cast<uint64_t>(kMaxVkReplyPayloadBytes - sizeof(uint32_t))) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }
        const uint64_t elem_size = ((flags & VK_QUERY_RESULT_64_BIT) != 0u) ? 8ULL : 4ULL;
        const uint64_t values_per_query =
            uint64_t{qp->result_count_per_query} +
            (((flags & VK_QUERY_RESULT_WITH_AVAILABILITY_BIT) != 0u) ? 1ULL : 0ULL);
        const uint64_t per_query_bytes = values_per_query * elem_size;
        if ((stride % elem_size) != 0ULL) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }
        if (query_count >= 1u) {
            uint64_t total_stride_bytes = 0ULL;
            if (!checked_mul_u64(static_cast<uint64_t>(query_count), stride, total_stride_bytes) ||
                total_stride_bytes > data_size) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
        }
        if (query_count == 1u && data_size < per_query_bytes) {
            return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
        }
        if (query_count > 1u) {
            uint64_t span_bytes = 0ULL;
            if (stride < per_query_bytes ||
                !checked_mul_u64(static_cast<uint64_t>(query_count - 1u), stride, span_bytes) ||
                span_bytes > std::numeric_limits<uint64_t>::max() - per_query_bytes ||
                span_bytes + per_query_bytes > data_size) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
        }
        if (query_count > 0u) {
            const bool require_written = (flags & VK_QUERY_RESULT_WAIT_BIT) != 0u;
            const uint8_t min_state = require_written
                                          ? VulkanResourceTable::QueryPoolEntry::kStateWritten
                                          : VulkanResourceTable::QueryPoolEntry::kStateReset;
            auto queries_ready = [&](const VulkanResourceTable::QueryPoolEntry& entry) noexcept {
                if (first_query > entry.written_queries.size() ||
                    query_count > entry.written_queries.size() - first_query) {
                    return false;
                }
                for (uint32_t q = 0u; q < query_count; ++q) {
                    if (entry.written_queries[first_query + q] < min_state) {
                        return false;
                    }
                }
                return true;
            };
            if (!queries_ready(*qp)) {
                return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
            }
            if (require_written && qp->last_use_serial > table.completed_serial()) {
                const VkResult wr = table.wait_for_serial_unlocked(table_lock, qp->last_use_serial);
                if (wr != VK_SUCCESS) {
                    return make_reply(wr, serial);
                }
                qp = table.find_query_pool(qp_id);
                if (qp == nullptr || qp->handle == VK_NULL_HANDLE) {
                    return make_reply(VK_ERROR_UNKNOWN, serial);
                }
                if (first_query >= qp->query_count || query_count > qp->query_count - first_query ||
                    !queries_ready(*qp)) {
                    return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
                }
            }
        }
        const auto& svc = table.services();
        std::vector<uint8_t> buf(static_cast<size_t>(data_size), 0u);
        if (query_count == 0u) {
            // Spec-compliant no-op; avoids unsigned (queryCount - 1) underflow in validation layers
            // (VUID-vkGetQueryPoolResults-dataSize-00817).
            VkWireWriter rw;
            if (!rw.write_bytes(buf)) {
                return make_reply(VK_ERROR_OUT_OF_HOST_MEMORY, serial);
            }
            return rw.finish_reply(VK_SUCCESS, serial);
        }
        const VkResult res = svc.vk->vkGetQueryPoolResults(
            svc.device,
            qp->handle,
            first_query,
            query_count,
            buf.size(),
            buf.empty() ? nullptr : buf.data(),
            stride,
            static_cast<VkQueryResultFlags>(flags));
        if (res != VK_SUCCESS && res != VK_NOT_READY) {
            return make_reply(res, serial);
        }
        VkWireWriter rw;
        if (!rw.write_bytes(buf)) {
            return make_reply(VK_ERROR_OUT_OF_HOST_MEMORY, serial);
        }
        return rw.finish_reply(res, serial);
    }

    VkResult handle_reset_query_pool(VkWireReader& reader, std::unique_lock<std::mutex>& table_lock) {
        uint64_t qp_id = 0ULL;
        uint32_t first_query = 0u;
        uint32_t query_count = 0u;
        if (!reader.read_pod(qp_id) || !reader.read_pod(first_query) ||
            !reader.read_pod(query_count) || !reader.at_end()) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        auto* qp = table.find_query_pool(qp_id);
        if (qp == nullptr || qp->handle == VK_NULL_HANDLE) {
            return VK_ERROR_UNKNOWN;
        }
        if (first_query >= qp->query_count || query_count > qp->query_count - first_query) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        if (query_count == 0u) {
            return VK_SUCCESS;
        }
        if (qp->last_use_serial > table.completed_serial()) {
            const VkResult wr = table.wait_for_serial_unlocked(table_lock, qp->last_use_serial);
            if (wr != VK_SUCCESS) {
                return wr;
            }
            qp = table.find_query_pool(qp_id);
            if (qp == nullptr || qp->handle == VK_NULL_HANDLE) {
                return VK_ERROR_UNKNOWN;
            }
            if (first_query >= qp->query_count || query_count > qp->query_count - first_query) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
        }
        const auto& svc = table.services();
        if (svc.vk->vkResetQueryPool == nullptr) {
            return VK_ERROR_EXTENSION_NOT_PRESENT;
        }
        if (svc.physical_device != VK_NULL_HANDLE &&
            (svc.host_caps.vk12_feature_bits & kVk12FeatHostQueryReset) == 0ULL) {
            return VK_ERROR_FEATURE_NOT_PRESENT;
        }
        svc.vk->vkResetQueryPool(svc.device, qp->handle, first_query, query_count);
        for (uint32_t q = 0u; q < query_count; ++q) {
            const uint32_t idx = first_query + q;
            if (idx < qp->written_queries.size()) {
                qp->written_queries[idx] = VulkanResourceTable::QueryPoolEntry::kStateReset;
            }
        }
        return VK_SUCCESS;
    }
};

VulkanWireDecoder::VulkanWireDecoder(VulkanHostServices services)
    : impl_(std::make_unique<Impl>(std::move(services))) {}

VulkanWireDecoder::~VulkanWireDecoder() {
    destroy_all();
}

bool VulkanWireDecoder::dispatch_packet(
    std::span<const uint8_t> req,
    std::vector<uint8_t>& out_reply) {
    out_reply.clear();
    if (!impl_) {
        out_reply = make_reply(VK_ERROR_INITIALIZATION_FAILED, 0ULL);
        return false;
    }

    std::unique_lock<std::mutex> lock(impl_->table.mutex());
    if (impl_->table.protocol_violated()) {
        out_reply = make_reply(VK_ERROR_DEVICE_LOST, 0ULL);
        return true;
    }
    (void)impl_->table.drain_retire_queue();

    QivVkPacketHeader hdr{};
    auto reader_opt = VkWireReader::open_packet(req, hdr);
    if (!reader_opt.has_value()) {
        impl_->table.mark_protocol_violation();
        out_reply = make_reply(VK_ERROR_INITIALIZATION_FAILED, 0ULL);
        return false;
    }

    const uint64_t serial = impl_->next_serial++;
    impl_->last_serial = serial;
    bool supported = true;
    out_reply = impl_->handle_packet(hdr, *reader_opt, serial, lock, supported);
    if (!lock.owns_lock()) {
        lock.lock();
    }
    if (out_reply.empty()) {
        out_reply = make_reply(VK_ERROR_OUT_OF_HOST_MEMORY, serial);
    }
    if (!supported) {
        impl_->table.mark_protocol_violation();
    } else {
        QivVkReplyHeader rhdr{};
        if (validate_vk_reply_header(out_reply.data(), out_reply.size(), rhdr) &&
            !is_benign_vk_result(static_cast<VkResult>(rhdr.vk_result))) {
            impl_->table.mark_protocol_violation();
        }
    }
    return supported;
}

bool VulkanWireDecoder::session_poisoned() const noexcept {
    return impl_ && impl_->table.protocol_violated();
}

void VulkanWireDecoder::request_abort() noexcept {
    if (impl_) {
        impl_->table.request_abort();
    }
}

void VulkanWireDecoder::destroy_all() noexcept {
    if (impl_) {
        impl_->table.destroy_all();
    }
}

VulkanResourceTable& VulkanWireDecoder::resource_table() noexcept {
    return impl_->table;
}

const VulkanResourceTable& VulkanWireDecoder::resource_table() const noexcept {
    return impl_->table;
}

uint64_t VulkanWireDecoder::last_serial() const noexcept {
    return impl_ ? impl_->last_serial : 0ULL;
}

} // namespace qiv::gfx

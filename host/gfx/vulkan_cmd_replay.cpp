// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "gfx/vulkan_cmd_replay.hpp"
#ifdef _WIN32
#include "gfx/angle_backend.hpp"
#include "gfx/texture_transcoder.hpp"
#endif
#include "gfx/vulkan_sync_thread.hpp"
#include "gfx/vulkan_wire_decoder.hpp"

#include "vk_qiv_opcodes.h"
#include "vk_qiv_pod_codecs.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <deque>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <unordered_set>
#include <utility>
#include <vector>

namespace qiv::gfx {

namespace {

constexpr uint32_t kVkImageLayoutPresentSrcKhr = 1000001002u;
constexpr uint32_t kVkImageLayoutSharedPresentKhr = 1000111000u;
constexpr uint32_t kMaxBlobCmdCount = 65536u;
constexpr uint32_t kMaxWireArray = 4096u;
constexpr uint32_t kMaxSubmitsPerCall = 256u;
constexpr uint32_t kMaxInstancesPerDraw = 65536u;
constexpr uint64_t kMaxVerticesPerDraw = 4ULL * 1024ULL * 1024ULL;
constexpr uint64_t kMaxVerticesPerCmdBuffer = 16ULL * 1024ULL * 1024ULL;
constexpr uint64_t kMaxWorkGroupsPerDispatch = 1ULL * 1024ULL * 1024ULL;
constexpr uint64_t kMaxWorkGroupsPerCmdBuffer = 4ULL * 1024ULL * 1024ULL;
constexpr uint32_t kMaxIndirectDrawsPerCmd = 65536u;
#ifdef _WIN32
constexpr uint32_t kKeyedMutexTimeoutMs = 1000u;
#endif

template <typename Fn>
[[nodiscard]] Fn pick_fn(Fn core_fn, Fn ext_fn) noexcept {
    return (core_fn != nullptr) ? core_fn : ext_fn;
}

[[nodiscard]] bool validate_guest_barrier_qfs(uint32_t src_qf, uint32_t dst_qf) noexcept {
    if (src_qf == VK_QUEUE_FAMILY_IGNORED && dst_qf == VK_QUEUE_FAMILY_IGNORED) {
        return true;
    }
    return src_qf == 0u && dst_qf == 0u;
}

[[nodiscard]] uint32_t translate_guest_qf(uint32_t guest_qf, const VulkanHostServices& svc) noexcept {
    if (guest_qf == VK_QUEUE_FAMILY_IGNORED || guest_qf == VK_QUEUE_FAMILY_EXTERNAL) {
        return guest_qf;
    }
    return svc.graphics_queue_family;
}

#ifdef _WIN32
[[nodiscard]] bool resolve_host_coherent_mem_type(
    const VulkanHostServices& svc,
    uint32_t allowed_bits,
    uint32_t& out_type,
    bool& out_coherent) noexcept {
    const uint32_t eligible =
        (allowed_bits == 0u) ? svc.host_coherent_type_mask : (svc.host_coherent_type_mask & allowed_bits);
    if (eligible == 0u) {
        return false;
    }
    if (svc.host_coherent_type_index != UINT32_MAX &&
        svc.host_coherent_type_index < svc.memory_properties.memoryTypeCount &&
        (eligible & (1u << svc.host_coherent_type_index)) != 0u) {
        out_type = svc.host_coherent_type_index;
        out_coherent = (svc.memory_properties.memoryTypes[out_type].propertyFlags &
                        VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0u;
        return true;
    }
    for (uint32_t i = 0u; i < svc.memory_properties.memoryTypeCount && i < 32u; ++i) {
        if ((eligible & (1u << i)) != 0u) {
            out_type = i;
            out_coherent = (svc.memory_properties.memoryTypes[i].propertyFlags &
                            VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0u;
            return true;
        }
    }
    return false;
}
#endif

[[nodiscard]] VkRect2D to_vk_rect2d(const vk_wire::WireRect2D& r) noexcept {
    return VkRect2D{{r.x, r.y}, {r.width, r.height}};
}

[[nodiscard]] VkViewport to_vk_viewport(const vk_wire::WireViewport& v) noexcept {
    return VkViewport{v.x, v.y, v.width, v.height, v.min_depth, v.max_depth};
}

[[nodiscard]] VkImageSubresourceLayers to_vk_subresource_layers(
    const vk_wire::WireImageSubresourceLayers& l) noexcept {
    return VkImageSubresourceLayers{
        static_cast<VkImageAspectFlags>(l.aspect_mask),
        l.mip_level,
        l.base_array_layer,
        l.layer_count,
    };
}

[[nodiscard]] VkImageSubresourceRange to_vk_subresource_range(
    const vk_wire::WireImageSubresourceRange& r) noexcept {
    return VkImageSubresourceRange{
        static_cast<VkImageAspectFlags>(r.aspect_mask),
        r.base_mip_level,
        r.level_count,
        r.base_array_layer,
        r.layer_count,
    };
}

[[nodiscard]] VkOffset3D to_vk_offset3d(const vk_wire::WireOffset3D& o) noexcept {
    return VkOffset3D{o.x, o.y, o.z};
}

[[nodiscard]] VkExtent3D to_vk_extent3d(const vk_wire::WireExtent3D& e) noexcept {
    return VkExtent3D{e.width, e.height, e.depth};
}

[[nodiscard]] VkClearValue to_vk_clear_value(const vk_wire::WireClearValue& cv) noexcept {
    VkClearValue out{};
    static_assert(sizeof(out) == sizeof(cv.words));
    std::memcpy(&out, cv.words, sizeof(out));
    return out;
}

[[nodiscard]] bool is_valid_image_layout(uint32_t layout) noexcept {
    switch (layout) {
        case VK_IMAGE_LAYOUT_UNDEFINED:
        case VK_IMAGE_LAYOUT_GENERAL:
        case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
        case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
        case VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL:
        case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
        case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
        case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
        case VK_IMAGE_LAYOUT_PREINITIALIZED:
        case VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL:
        case VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_STENCIL_READ_ONLY_OPTIMAL:
        case VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL:
        case VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL:
        case VK_IMAGE_LAYOUT_STENCIL_ATTACHMENT_OPTIMAL:
        case VK_IMAGE_LAYOUT_STENCIL_READ_ONLY_OPTIMAL:
        case VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL:
        case VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL:
        case kVkImageLayoutPresentSrcKhr:
        case kVkImageLayoutSharedPresentKhr:
            return true;
        default:
            return false;
    }
}

[[nodiscard]] bool is_valid_core_vk_format(uint32_t fmt) noexcept {
    return fmt > static_cast<uint32_t>(VK_FORMAT_UNDEFINED) &&
           fmt <= static_cast<uint32_t>(VK_FORMAT_ASTC_12x12_SRGB_BLOCK);
}

[[nodiscard]] bool is_depth_only_vk_format(uint32_t fmt) noexcept {
    return fmt == static_cast<uint32_t>(VK_FORMAT_D16_UNORM) ||
           fmt == static_cast<uint32_t>(VK_FORMAT_X8_D24_UNORM_PACK32) ||
           fmt == static_cast<uint32_t>(VK_FORMAT_D32_SFLOAT);
}

[[nodiscard]] bool is_stencil_only_vk_format(uint32_t fmt) noexcept {
    return fmt == static_cast<uint32_t>(VK_FORMAT_S8_UINT);
}

[[nodiscard]] bool is_depth_stencil_combined_vk_format(uint32_t fmt) noexcept {
    return fmt == static_cast<uint32_t>(VK_FORMAT_D16_UNORM_S8_UINT) ||
           fmt == static_cast<uint32_t>(VK_FORMAT_D24_UNORM_S8_UINT) ||
           fmt == static_cast<uint32_t>(VK_FORMAT_D32_SFLOAT_S8_UINT);
}

[[nodiscard]] bool is_depth_or_stencil_vk_format(uint32_t fmt) noexcept {
    return is_depth_only_vk_format(fmt) ||
           is_stencil_only_vk_format(fmt) ||
           is_depth_stencil_combined_vk_format(fmt);
}

[[nodiscard]] bool is_compressed_vk_format(uint32_t fmt) noexcept {
    return fmt >= static_cast<uint32_t>(VK_FORMAT_BC1_RGB_UNORM_BLOCK) &&
           fmt <= static_cast<uint32_t>(VK_FORMAT_ASTC_12x12_SRGB_BLOCK);
}

[[nodiscard]] bool is_64bit_gt2_comp_vk_format(uint32_t fmt) noexcept {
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

[[nodiscard]] bool is_separate_ds_layout(uint32_t lay) noexcept {
    return lay == static_cast<uint32_t>(VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL) ||
           lay == static_cast<uint32_t>(VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL) ||
           lay == static_cast<uint32_t>(VK_IMAGE_LAYOUT_STENCIL_ATTACHMENT_OPTIMAL) ||
           lay == static_cast<uint32_t>(VK_IMAGE_LAYOUT_STENCIL_READ_ONLY_OPTIMAL);
}

[[nodiscard]] bool is_layout_compatible_with_format(
    uint32_t layout,
    uint32_t format,
    bool separate_ds_enabled) noexcept {
    if (!separate_ds_enabled && is_separate_ds_layout(layout)) {
        return false;
    }
    const bool is_ds = is_depth_or_stencil_vk_format(format);
    if (is_ds) {
        return layout != static_cast<uint32_t>(VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    }
    return layout != static_cast<uint32_t>(VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL) &&
           layout != static_cast<uint32_t>(VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL) &&
           layout != static_cast<uint32_t>(VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL) &&
           layout != static_cast<uint32_t>(VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_STENCIL_READ_ONLY_OPTIMAL) &&
           !is_separate_ds_layout(layout);
}

[[nodiscard]] bool is_layout_compatible_with_usage(uint32_t layout, uint32_t usage) noexcept {
    if (usage == 0u) {
        return true;
    }
    switch (static_cast<VkImageLayout>(layout)) {
        case VK_IMAGE_LAYOUT_UNDEFINED:
        case VK_IMAGE_LAYOUT_PREINITIALIZED:
        case VK_IMAGE_LAYOUT_GENERAL:
            return true;
        case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
            return (usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) != 0u;
        case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
        case VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL:
        case VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL:
        case VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_STENCIL_READ_ONLY_OPTIMAL:
        case VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL:
        case VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL:
        case VK_IMAGE_LAYOUT_STENCIL_ATTACHMENT_OPTIMAL:
        case VK_IMAGE_LAYOUT_STENCIL_READ_ONLY_OPTIMAL:
            return (usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT) != 0u;
        case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
            return (usage & (VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT)) != 0u;
        case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
            return (usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) != 0u;
        case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
            return (usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT) != 0u;
        case VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL:
            return (usage & (VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT |
                             VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)) != 0u;
        case VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL:
            return (usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                             VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)) != 0u;
        default:
            return false;
    }
}

[[nodiscard]] uint64_t allowed_stage2_mask(const VulkanHostServices& svc) noexcept {
    uint64_t mask =
        VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT |
        VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT |
        VK_PIPELINE_STAGE_2_VERTEX_INPUT_BIT |
        VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT |
        VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
        VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
        VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT |
        VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT |
        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT |
        VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT |
        VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT |
        VK_PIPELINE_STAGE_2_HOST_BIT |
        VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT |
        VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT |
        VK_PIPELINE_STAGE_2_COPY_BIT |
        VK_PIPELINE_STAGE_2_RESOLVE_BIT |
        VK_PIPELINE_STAGE_2_BLIT_BIT |
        VK_PIPELINE_STAGE_2_CLEAR_BIT |
        VK_PIPELINE_STAGE_2_INDEX_INPUT_BIT |
        VK_PIPELINE_STAGE_2_VERTEX_ATTRIBUTE_INPUT_BIT |
        VK_PIPELINE_STAGE_2_PRE_RASTERIZATION_SHADERS_BIT;
    const bool enforce_feats = (svc.physical_device != VK_NULL_HANDLE);
    if (!enforce_feats || (svc.host_caps.feature_bits & kVkFeatGeometryShader) != 0ULL) {
        mask |= VK_PIPELINE_STAGE_2_GEOMETRY_SHADER_BIT;
    }
    if (!enforce_feats || (svc.host_caps.feature_bits & kVkFeatTessellationShader) != 0ULL) {
        mask |= VK_PIPELINE_STAGE_2_TESSELLATION_CONTROL_SHADER_BIT |
                VK_PIPELINE_STAGE_2_TESSELLATION_EVALUATION_SHADER_BIT;
    }
    return mask;
}

[[nodiscard]] uint32_t allowed_stage1_mask(const VulkanHostServices& svc) noexcept {
    return static_cast<uint32_t>(allowed_stage2_mask(svc) & 0xFFFFFFFFULL);
}

[[nodiscard]] uint64_t allowed_access2_for_stage2(uint64_t stage_mask) noexcept {
    constexpr uint64_t kShaderAccess =
        VK_ACCESS_2_UNIFORM_READ_BIT |
        VK_ACCESS_2_SHADER_READ_BIT |
        VK_ACCESS_2_SHADER_WRITE_BIT |
        VK_ACCESS_2_SHADER_SAMPLED_READ_BIT |
        VK_ACCESS_2_SHADER_STORAGE_READ_BIT |
        VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
    constexpr uint64_t kGraphicsAccess =
        VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT |
        VK_ACCESS_2_INDEX_READ_BIT |
        VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT |
        kShaderAccess |
        VK_ACCESS_2_INPUT_ATTACHMENT_READ_BIT |
        VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT |
        VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT |
        VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
        VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
        VK_ACCESS_2_MEMORY_READ_BIT |
        VK_ACCESS_2_MEMORY_WRITE_BIT;
    constexpr uint64_t kAllCmdAccess =
        kGraphicsAccess |
        VK_ACCESS_2_TRANSFER_READ_BIT |
        VK_ACCESS_2_TRANSFER_WRITE_BIT;

    uint64_t allowed = 0ULL;
    if ((stage_mask & VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT) != 0ULL) {
        allowed |= kAllCmdAccess;
    }
    if ((stage_mask & VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT) != 0ULL) {
        allowed |= kGraphicsAccess;
    }
    if ((stage_mask & VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT) != 0ULL) {
        allowed |= VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT;
    }
    if ((stage_mask & (VK_PIPELINE_STAGE_2_VERTEX_INPUT_BIT | VK_PIPELINE_STAGE_2_INDEX_INPUT_BIT)) != 0ULL) {
        allowed |= VK_ACCESS_2_INDEX_READ_BIT;
    }
    if ((stage_mask & (VK_PIPELINE_STAGE_2_VERTEX_INPUT_BIT | VK_PIPELINE_STAGE_2_VERTEX_ATTRIBUTE_INPUT_BIT)) != 0ULL) {
        allowed |= VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT;
    }
    constexpr uint64_t kAnyShaderStage =
        VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT |
        VK_PIPELINE_STAGE_2_TESSELLATION_CONTROL_SHADER_BIT |
        VK_PIPELINE_STAGE_2_TESSELLATION_EVALUATION_SHADER_BIT |
        VK_PIPELINE_STAGE_2_GEOMETRY_SHADER_BIT |
        VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT |
        VK_PIPELINE_STAGE_2_PRE_RASTERIZATION_SHADERS_BIT;
    if ((stage_mask & kAnyShaderStage) != 0ULL) {
        allowed |= kShaderAccess;
    }
    if ((stage_mask & VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT) != 0ULL) {
        allowed |= VK_ACCESS_2_INPUT_ATTACHMENT_READ_BIT;
    }
    if ((stage_mask & (VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT)) != 0ULL) {
        allowed |= VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    }
    if ((stage_mask & VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT) != 0ULL) {
        allowed |= VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
    }
    constexpr uint64_t kTransferReadWriteStages =
        VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT |
        VK_PIPELINE_STAGE_2_COPY_BIT |
        VK_PIPELINE_STAGE_2_RESOLVE_BIT |
        VK_PIPELINE_STAGE_2_BLIT_BIT;
    if ((stage_mask & kTransferReadWriteStages) != 0ULL) {
        allowed |= VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT;
    }
    if ((stage_mask & VK_PIPELINE_STAGE_2_CLEAR_BIT) != 0ULL) {
        allowed |= VK_ACCESS_2_TRANSFER_WRITE_BIT;
    }
    if ((stage_mask & VK_PIPELINE_STAGE_2_HOST_BIT) != 0ULL) {
        allowed |= VK_ACCESS_2_HOST_READ_BIT | VK_ACCESS_2_HOST_WRITE_BIT;
    }
    if (stage_mask != 0ULL) {
        allowed |= VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
    }
    return allowed;
}

[[nodiscard]] bool validate_stage_access_v1(
    uint32_t stage_mask,
    uint32_t access_mask,
    const VulkanHostServices& svc) noexcept {
    if (stage_mask == 0u || (stage_mask & ~allowed_stage1_mask(svc)) != 0u) {
        return false;
    }
    const uint64_t allowed = allowed_access2_for_stage2(static_cast<uint64_t>(stage_mask)) & 0xFFFFFFFFULL;
    return (static_cast<uint64_t>(access_mask) & ~allowed) == 0ULL;
}

[[nodiscard]] bool validate_stage_access_v2(
    uint64_t stage_mask,
    uint64_t access_mask,
    const VulkanHostServices& svc) noexcept {
    if ((stage_mask & ~allowed_stage2_mask(svc)) != 0ULL) {
        return false;
    }
    const uint64_t allowed = allowed_access2_for_stage2(stage_mask);
    return (access_mask & ~allowed) == 0ULL;
}

[[nodiscard]] bool validate_dep_flags(uint32_t dep_flags, bool in_render_pass) noexcept {
    constexpr uint32_t kAllowedDep =
        VK_DEPENDENCY_BY_REGION_BIT | VK_DEPENDENCY_DEVICE_GROUP_BIT | VK_DEPENDENCY_VIEW_LOCAL_BIT;
    if ((dep_flags & ~kAllowedDep) != 0u) {
        return false;
    }
    if (!in_render_pass && (dep_flags & VK_DEPENDENCY_VIEW_LOCAL_BIT) != 0u) {
        return false;
    }
    return true;
}

[[nodiscard]] uint64_t expand_subpass_dep_stage_mask(uint32_t m) noexcept {
    constexpr uint64_t kAllGraphics =
        VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_2_VERTEX_INPUT_BIT |
        VK_PIPELINE_STAGE_2_INDEX_INPUT_BIT | VK_PIPELINE_STAGE_2_VERTEX_ATTRIBUTE_INPUT_BIT |
        VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_TESSELLATION_CONTROL_SHADER_BIT |
        VK_PIPELINE_STAGE_2_TESSELLATION_EVALUATION_SHADER_BIT | VK_PIPELINE_STAGE_2_GEOMETRY_SHADER_BIT |
        VK_PIPELINE_STAGE_2_PRE_RASTERIZATION_SHADERS_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
        VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT |
        VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT;
    constexpr uint64_t kTransferBits =
        VK_PIPELINE_STAGE_2_TRANSFER_BIT | VK_PIPELINE_STAGE_2_COPY_BIT |
        VK_PIPELINE_STAGE_2_RESOLVE_BIT | VK_PIPELINE_STAGE_2_BLIT_BIT | VK_PIPELINE_STAGE_2_CLEAR_BIT;
    uint64_t out = m;
    if ((m & VK_PIPELINE_STAGE_VERTEX_INPUT_BIT) != 0u) {
        out |= VK_PIPELINE_STAGE_2_INDEX_INPUT_BIT | VK_PIPELINE_STAGE_2_VERTEX_ATTRIBUTE_INPUT_BIT;
    }
    if ((m & VK_PIPELINE_STAGE_TRANSFER_BIT) != 0u) {
        out |= kTransferBits;
    }
    if ((m & VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT) != 0u) {
        out |= kAllGraphics;
    }
    if ((m & VK_PIPELINE_STAGE_ALL_COMMANDS_BIT) != 0u) {
        out |= kAllGraphics | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | kTransferBits;
    }
    return out;
}

[[nodiscard]] uint64_t expand_subpass_dep_access_mask(uint32_t m) noexcept {
    constexpr uint64_t kAllReads =
        VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_2_INDEX_READ_BIT |
        VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_2_UNIFORM_READ_BIT |
        VK_ACCESS_2_INPUT_ATTACHMENT_READ_BIT | VK_ACCESS_2_SHADER_READ_BIT |
        VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT |
        VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
        VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_HOST_READ_BIT | VK_ACCESS_2_MEMORY_READ_BIT;
    constexpr uint64_t kAllWrites =
        VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT |
        VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
        VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_HOST_WRITE_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
    uint64_t out = m;
    if ((m & VK_ACCESS_SHADER_READ_BIT) != 0u) {
        out |= VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT;
    }
    if ((m & VK_ACCESS_SHADER_WRITE_BIT) != 0u) {
        out |= VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
    }
    if ((m & VK_ACCESS_MEMORY_READ_BIT) != 0u) {
        out |= kAllReads;
    }
    if ((m & VK_ACCESS_MEMORY_WRITE_BIT) != 0u) {
        out |= kAllWrites;
    }
    return out;
}

[[nodiscard]] bool validate_render_pass_self_dep(
    const VulkanResourceTable::RenderPassCompatSig* rp_sig,
    uint32_t cur_sp,
    uint32_t cmd_dep_flags,
    uint64_t cmd_src_stage,
    uint64_t cmd_dst_stage,
    uint64_t cmd_src_access,
    uint64_t cmd_dst_access) noexcept {
    if (rp_sig == nullptr || cur_sp >= rp_sig->subpasses.size()) {
        return false;
    }
    if ((cmd_dep_flags & VK_DEPENDENCY_VIEW_LOCAL_BIT) != 0u &&
        rp_sig->subpasses[cur_sp].view_mask == 0u) {
        return false;
    }
    for (const auto& dep : rp_sig->dependencies) {
        if (dep.src_subpass != cur_sp || dep.dst_subpass != cur_sp) {
            continue;
        }
        if ((dep.dependency_flags & VK_DEPENDENCY_BY_REGION_BIT) != 0u &&
            (cmd_dep_flags & VK_DEPENDENCY_BY_REGION_BIT) == 0u) {
            continue;
        }
        if ((dep.dependency_flags & VK_DEPENDENCY_VIEW_LOCAL_BIT) != 0u &&
            (cmd_dep_flags & VK_DEPENDENCY_VIEW_LOCAL_BIT) == 0u) {
            continue;
        }
        if ((cmd_src_stage & ~expand_subpass_dep_stage_mask(dep.src_stage_mask)) == 0ULL &&
            (cmd_dst_stage & ~expand_subpass_dep_stage_mask(dep.dst_stage_mask)) == 0ULL &&
            (cmd_src_access & ~expand_subpass_dep_access_mask(dep.src_access_mask)) == 0ULL &&
            (cmd_dst_access & ~expand_subpass_dep_access_mask(dep.dst_access_mask)) == 0ULL) {
            return true;
        }
    }
    return false;
}

constexpr uint32_t kMaxTrackedSubresourcesPerOp = 256u;

[[nodiscard]] uint32_t make_subresource_key(
    uint32_t plane,
    uint32_t mip,
    uint32_t layer,
    uint32_t array_layers) noexcept {
    return (plane << 24u) | (mip * array_layers + layer);
}

[[nodiscard]] bool validate_barrier_aspect_for_format(
    uint32_t aspect_mask,
    uint32_t format,
    bool separate_ds_enabled) noexcept {
    if (is_depth_only_vk_format(format)) {
        return aspect_mask == static_cast<uint32_t>(VK_IMAGE_ASPECT_DEPTH_BIT);
    }
    if (is_stencil_only_vk_format(format)) {
        return aspect_mask == static_cast<uint32_t>(VK_IMAGE_ASPECT_STENCIL_BIT);
    }
    if (is_depth_stencil_combined_vk_format(format)) {
        constexpr uint32_t kBoth = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
        if ((aspect_mask & ~kBoth) != 0u || aspect_mask == 0u) {
            return false;
        }
        if (!separate_ds_enabled && aspect_mask != kBoth) {
            return false;
        }
        return true;
    }
    return aspect_mask == static_cast<uint32_t>(VK_IMAGE_ASPECT_COLOR_BIT);
}

void image_plane_aspects(
    uint32_t host_format,
    uint32_t plane,
    bool& out_is_depth,
    bool& out_is_stencil) noexcept {
    if (is_depth_stencil_combined_vk_format(host_format)) {
        out_is_depth = (plane == 0u);
        out_is_stencil = (plane == 1u);
    } else if (is_stencil_only_vk_format(host_format)) {
        out_is_depth = false;
        out_is_stencil = true;
    } else if (is_depth_or_stencil_vk_format(host_format)) {
        out_is_depth = true;
        out_is_stencil = false;
    } else {
        out_is_depth = false;
        out_is_stencil = false;
    }
}

[[nodiscard]] bool image_layouts_match(
    uint32_t expected_lay,
    uint32_t actual_lay,
    bool is_depth_plane,
    bool is_stencil_plane) noexcept {
    if (actual_lay == static_cast<uint32_t>(VK_IMAGE_LAYOUT_UNDEFINED) ||
        actual_lay == static_cast<uint32_t>(VK_IMAGE_LAYOUT_PREINITIALIZED) ||
        expected_lay == static_cast<uint32_t>(VK_IMAGE_LAYOUT_UNDEFINED) ||
        expected_lay == static_cast<uint32_t>(VK_IMAGE_LAYOUT_PREINITIALIZED)) {
        return false;
    }
    if (expected_lay == actual_lay) {
        return true;
    }
    auto is_read_only_for_plane = [&](uint32_t lay) noexcept -> bool {
        if (lay == static_cast<uint32_t>(VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL) ||
            lay == static_cast<uint32_t>(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)) {
            return true;
        }
        if (is_depth_plane) {
            return lay == static_cast<uint32_t>(VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL) ||
                   lay == static_cast<uint32_t>(VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL) ||
                   lay == static_cast<uint32_t>(VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL);
        }
        if (is_stencil_plane) {
            return lay == static_cast<uint32_t>(VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL) ||
                   lay == static_cast<uint32_t>(VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_STENCIL_READ_ONLY_OPTIMAL) ||
                   lay == static_cast<uint32_t>(VK_IMAGE_LAYOUT_STENCIL_READ_ONLY_OPTIMAL);
        }
        return false;
    };
    if ((expected_lay == static_cast<uint32_t>(VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL) &&
         is_read_only_for_plane(actual_lay)) ||
        (actual_lay == static_cast<uint32_t>(VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL) &&
         is_read_only_for_plane(expected_lay))) {
        return true;
    }
    auto is_attachment_for_plane = [&](uint32_t lay) noexcept -> bool {
        if (lay == static_cast<uint32_t>(VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL)) {
            return true;
        }
        if (!is_depth_plane && !is_stencil_plane) {
            return lay == static_cast<uint32_t>(VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        }
        if (is_depth_plane) {
            return lay == static_cast<uint32_t>(VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL) ||
                   lay == static_cast<uint32_t>(VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_STENCIL_READ_ONLY_OPTIMAL) ||
                   lay == static_cast<uint32_t>(VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL);
        }
        return lay == static_cast<uint32_t>(VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL) ||
               lay == static_cast<uint32_t>(VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL) ||
               lay == static_cast<uint32_t>(VK_IMAGE_LAYOUT_STENCIL_ATTACHMENT_OPTIMAL);
    };
    if ((expected_lay == static_cast<uint32_t>(VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL) &&
         is_attachment_for_plane(actual_lay)) ||
        (actual_lay == static_cast<uint32_t>(VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL) &&
         is_attachment_for_plane(expected_lay))) {
        return true;
    }
    if (is_depth_plane) {
        auto is_ds_depth_ro = [](uint32_t l) noexcept {
            return l == static_cast<uint32_t>(VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL) ||
                   l == static_cast<uint32_t>(VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL) ||
                   l == static_cast<uint32_t>(VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL);
        };
        if (is_ds_depth_ro(expected_lay) && is_ds_depth_ro(actual_lay)) {
            return true;
        }
    }
    if (is_stencil_plane) {
        auto is_ds_stencil_ro = [](uint32_t l) noexcept {
            return l == static_cast<uint32_t>(VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL) ||
                   l == static_cast<uint32_t>(VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_STENCIL_READ_ONLY_OPTIMAL) ||
                   l == static_cast<uint32_t>(VK_IMAGE_LAYOUT_STENCIL_READ_ONLY_OPTIMAL);
        };
        if (is_ds_stencil_ro(expected_lay) && is_ds_stencil_ro(actual_lay)) {
            return true;
        }
    }
    return false;
}

struct CbImageLayoutTracker {
    VulkanResourceTable::ImageSubresourceLayoutMap first_required;
    VulkanResourceTable::ImageSubresourceLayoutMap current;

    template <typename Fn>
    static bool for_each_subresource(
        const VulkanResourceTable::ImageEntry& img,
        uint32_t aspect_mask,
        uint32_t base_mip,
        uint32_t level_count,
        uint32_t base_layer,
        uint32_t layer_count,
        Fn&& fn) {
        const uint32_t mips =
            (level_count == VK_REMAINING_MIP_LEVELS) ? (img.mip_levels - base_mip) : level_count;
        const uint32_t layers =
            (layer_count == VK_REMAINING_ARRAY_LAYERS) ? (img.array_layers - base_layer) : layer_count;
        const bool combined_ds = is_depth_stencil_combined_vk_format(img.host_format);
        std::array<uint32_t, 2> planes{};
        uint32_t plane_count = 0u;
        if (combined_ds) {
            if ((aspect_mask & VK_IMAGE_ASPECT_DEPTH_BIT) != 0u) {
                planes[plane_count++] = 0u;
            }
            if ((aspect_mask & VK_IMAGE_ASPECT_STENCIL_BIT) != 0u) {
                planes[plane_count++] = 1u;
            }
        } else {
            planes[plane_count++] = 0u;
        }
        uint32_t visited = 0u;
        for (uint32_t p = 0u; p < plane_count; ++p) {
            for (uint32_t m = 0u; m < mips; ++m) {
                for (uint32_t l = 0u; l < layers; ++l) {
                    if (visited >= kMaxTrackedSubresourcesPerOp) {
                        return true;
                    }
                    ++visited;
                    const uint32_t key =
                        make_subresource_key(planes[p], base_mip + m, base_layer + l, img.array_layers);
                    if (!fn(key)) {
                        return false;
                    }
                }
            }
        }
        return true;
    }

    [[nodiscard]] bool check_and_transition(
        uint64_t img_id,
        const VulkanResourceTable::ImageEntry& img,
        uint32_t aspect_mask,
        uint32_t base_mip,
        uint32_t level_count,
        uint32_t base_layer,
        uint32_t layer_count,
        uint32_t old_layout,
        uint32_t new_layout) {
        auto& cur_map = current[img_id];
        auto& req_map = first_required[img_id];
        // Validate first before mutating so a rejected command leaves tracker clean.
        const bool ok = for_each_subresource(
            img, aspect_mask, base_mip, level_count, base_layer, layer_count,
            [&](uint32_t key) {
                if (old_layout == static_cast<uint32_t>(VK_IMAGE_LAYOUT_UNDEFINED)) {
                    return true;
                }
                bool is_d = false;
                bool is_s = false;
                image_plane_aspects(img.host_format, key >> 24u, is_d, is_s);
                const auto it = cur_map.find(key);
                if (it != cur_map.end()) {
                    return image_layouts_match(old_layout, it->second, is_d, is_s);
                }
                if (const auto rit = req_map.find(key); rit != req_map.end()) {
                    return image_layouts_match(old_layout, rit->second, is_d, is_s);
                }
                return true;
            });
        if (!ok) {
            return false;
        }
        (void)for_each_subresource(
            img, aspect_mask, base_mip, level_count, base_layer, layer_count,
            [&](uint32_t key) {
                if (cur_map.find(key) == cur_map.end() &&
                    old_layout != static_cast<uint32_t>(VK_IMAGE_LAYOUT_UNDEFINED)) {
                    auto [rit, inserted] = req_map.try_emplace(key, old_layout);
                    if (!inserted &&
                        (rit->second == static_cast<uint32_t>(VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL) ||
                         rit->second == static_cast<uint32_t>(VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL)) &&
                        old_layout != rit->second) {
                        rit->second = old_layout;
                    }
                }
                cur_map[key] = new_layout;
                return true;
            });
        return true;
    }

    [[nodiscard]] bool check_initial_layout(
        uint64_t img_id,
        const VulkanResourceTable::ImageEntry& img,
        uint32_t aspect_mask,
        uint32_t base_mip,
        uint32_t level_count,
        uint32_t base_layer,
        uint32_t layer_count,
        uint32_t init_layout,
        bool has_stencil_init,
        uint32_t stencil_init_layout) {
        auto& cur_map = current[img_id];
        auto& req_map = first_required[img_id];
        const bool ok = for_each_subresource(
            img, aspect_mask, base_mip, level_count, base_layer, layer_count,
            [&](uint32_t key) {
                bool is_d = false;
                bool is_s = false;
                image_plane_aspects(img.host_format, key >> 24u, is_d, is_s);
                const uint32_t eff_init = (has_stencil_init && is_s) ? stencil_init_layout : init_layout;
                if (eff_init == static_cast<uint32_t>(VK_IMAGE_LAYOUT_UNDEFINED)) {
                    return true;
                }
                if (const auto it = cur_map.find(key); it != cur_map.end()) {
                    return image_layouts_match(eff_init, it->second, is_d, is_s);
                }
                if (const auto rit = req_map.find(key); rit != req_map.end()) {
                    return image_layouts_match(eff_init, rit->second, is_d, is_s);
                }
                return true;
            });
        if (!ok) {
            return false;
        }
        (void)for_each_subresource(
            img, aspect_mask, base_mip, level_count, base_layer, layer_count,
            [&](uint32_t key) {
                bool is_d = false;
                bool is_s = false;
                image_plane_aspects(img.host_format, key >> 24u, is_d, is_s);
                const uint32_t eff_init = (has_stencil_init && is_s) ? stencil_init_layout : init_layout;
                if (eff_init != static_cast<uint32_t>(VK_IMAGE_LAYOUT_UNDEFINED)) {
                    if (cur_map.find(key) == cur_map.end()) {
                        req_map.try_emplace(key, eff_init);
                        cur_map[key] = eff_init;
                    }
                }
                return true;
            });
        return true;
    }

    void set_current_layout(
        uint64_t img_id,
        const VulkanResourceTable::ImageEntry& img,
        uint32_t aspect_mask,
        uint32_t base_mip,
        uint32_t level_count,
        uint32_t base_layer,
        uint32_t layer_count,
        uint32_t new_layout,
        bool has_stencil_layout = false,
        uint32_t stencil_layout = 0u) {
        auto& cur_map = current[img_id];
        (void)for_each_subresource(
            img, aspect_mask, base_mip, level_count, base_layer, layer_count,
            [&](uint32_t key) {
                bool is_d = false;
                bool is_s = false;
                image_plane_aspects(img.host_format, key >> 24u, is_d, is_s);
                cur_map[key] = (has_stencil_layout && is_s) ? stencil_layout : new_layout;
                return true;
            });
    }

    [[nodiscard]] bool check_descriptor_layout(
        uint64_t img_id,
        const VulkanResourceTable::ImageEntry& img,
        uint32_t aspect_mask,
        uint32_t base_mip,
        uint32_t level_count,
        uint32_t base_layer,
        uint32_t layer_count,
        uint32_t desc_layout) const {
        const auto cur_it = current.find(img_id);
        const auto req_it = first_required.find(img_id);
        return for_each_subresource(
            img, aspect_mask, base_mip, level_count, base_layer, layer_count,
            [&](uint32_t key) {
                bool is_d = false;
                bool is_s = false;
                image_plane_aspects(img.host_format, key >> 24u, is_d, is_s);
                if (cur_it != current.end()) {
                    if (const auto kit = cur_it->second.find(key); kit != cur_it->second.end()) {
                        return image_layouts_match(desc_layout, kit->second, is_d, is_s);
                    }
                }
                if (req_it != first_required.end()) {
                    if (const auto rit = req_it->second.find(key); rit != req_it->second.end()) {
                        return image_layouts_match(desc_layout, rit->second, is_d, is_s);
                    }
                }
                return true;
            });
    }

    void record_descriptor_layout(
        uint64_t img_id,
        const VulkanResourceTable::ImageEntry& img,
        uint32_t aspect_mask,
        uint32_t base_mip,
        uint32_t level_count,
        uint32_t base_layer,
        uint32_t layer_count,
        uint32_t desc_layout) {
        const auto cur_it = current.find(img_id);
        auto& req_map = first_required[img_id];
        (void)for_each_subresource(
            img, aspect_mask, base_mip, level_count, base_layer, layer_count,
            [&](uint32_t key) {
                if (cur_it != current.end() && cur_it->second.find(key) != cur_it->second.end()) {
                    return true;
                }
                auto [rit, inserted] = req_map.try_emplace(key, desc_layout);
                if (!inserted &&
                    (rit->second == static_cast<uint32_t>(VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL) ||
                     rit->second == static_cast<uint32_t>(VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL)) &&
                    desc_layout != rit->second) {
                    rit->second = desc_layout;
                }
                return true;
            });
    }

    [[nodiscard]] bool check_and_merge_secondary(
        VulkanResourceTable& table,
        const VulkanResourceTable::CommandBufferEntry& scb) {
        for (const auto& [img_id, req_map] : scb.image_layout_first_required) {
            const auto* img = table.find_image(img_id);
            if (img == nullptr || img->is_swapchain_image) {
                continue;
            }
            const auto cur_it = current.find(img_id);
            const auto self_req_it = first_required.find(img_id);
            for (const auto& [key, expected_lay] : req_map) {
                bool is_d = false;
                bool is_s = false;
                image_plane_aspects(img->host_format, key >> 24u, is_d, is_s);
                if (cur_it != current.end()) {
                    if (const auto kit = cur_it->second.find(key); kit != cur_it->second.end()) {
                        if (!image_layouts_match(expected_lay, kit->second, is_d, is_s)) {
                            return false;
                        }
                        continue;
                    }
                }
                if (self_req_it != first_required.end()) {
                    if (const auto rit = self_req_it->second.find(key); rit != self_req_it->second.end()) {
                        if (!image_layouts_match(expected_lay, rit->second, is_d, is_s)) {
                            return false;
                        }
                    }
                }
            }
        }
        for (const auto& [img_id, req_map] : scb.image_layout_first_required) {
            const auto cur_it = current.find(img_id);
            auto& dst_req = first_required[img_id];
            for (const auto& [key, expected_lay] : req_map) {
                if (cur_it != current.end() && cur_it->second.find(key) != cur_it->second.end()) {
                    continue;
                }
                dst_req.try_emplace(key, expected_lay);
            }
        }
        for (const auto& [img_id, exit_map] : scb.image_layout_exit) {
            auto& dst_cur = current[img_id];
            for (const auto& [key, new_lay] : exit_map) {
                dst_cur[key] = new_lay;
            }
        }
        return true;
    }

    [[nodiscard]] bool expect_layout(
        uint64_t img_id,
        const VulkanResourceTable::ImageEntry& img,
        uint32_t aspect_mask,
        uint32_t base_mip,
        uint32_t level_count,
        uint32_t base_layer,
        uint32_t layer_count,
        uint32_t expected_layout) {
        return check_and_transition(
            img_id, img, aspect_mask, base_mip, level_count, base_layer, layer_count,
            expected_layout, expected_layout);
    }
};

[[nodiscard]] bool is_valid_bind_point(uint32_t bind_point) noexcept {
    return bind_point == static_cast<uint32_t>(VK_PIPELINE_BIND_POINT_GRAPHICS) ||
           bind_point == static_cast<uint32_t>(VK_PIPELINE_BIND_POINT_COMPUTE);
}

[[nodiscard]] bool validate_buffer_span(
    uint64_t buf_size,
    uint64_t offset,
    uint64_t size,
    bool allow_whole_size = false,
    uint64_t align = 1ULL) noexcept {
    if (align > 1ULL && (offset % align) != 0ULL) {
        return false;
    }
    if (allow_whole_size && size == VK_WHOLE_SIZE) {
        return offset < buf_size;
    }
    if (size == 0ULL) {
        return false;
    }
    if (align > 1ULL && (size % align) != 0ULL) {
        return false;
    }
    return offset <= buf_size && size <= buf_size - offset;
}

[[nodiscard]] bool memory_bindings_overlap(
    uint64_t mem_a,
    uint64_t off_a,
    uint64_t size_a,
    uint64_t mem_b,
    uint64_t off_b,
    uint64_t size_b) noexcept {
    if (mem_a == 0ULL || mem_a != mem_b || size_a == 0ULL || size_b == 0ULL) {
        return false;
    }
    if (off_a > UINT64_MAX - size_a || off_b > UINT64_MAX - size_b) {
        return true;
    }
    const uint64_t end_a = off_a + size_a;
    const uint64_t end_b = off_b + size_b;
    return off_a < end_b && off_b < end_a;
}

[[nodiscard]] bool buffer_copy_regions_overlap_in_memory(
    const VulkanResourceTable::BufferEntry& src,
    const VulkanResourceTable::BufferEntry& dst,
    std::span<const vk_wire::WireBufferCopy> regs) {
    if (src.bound_memory_id == 0ULL || src.bound_memory_id != dst.bound_memory_id) {
        return false;
    }
    std::vector<std::pair<uint64_t, uint64_t>> src_ivs;
    std::vector<std::pair<uint64_t, uint64_t>> dst_ivs;
    src_ivs.reserve(regs.size());
    dst_ivs.reserve(regs.size());
    for (const auto& wc : regs) {
        if (src.bound_memory_offset > UINT64_MAX - wc.src_offset ||
            dst.bound_memory_offset > UINT64_MAX - wc.dst_offset) {
            return true;
        }
        const uint64_t s0 = src.bound_memory_offset + wc.src_offset;
        const uint64_t d0 = dst.bound_memory_offset + wc.dst_offset;
        if (s0 > UINT64_MAX - wc.size || d0 > UINT64_MAX - wc.size) {
            return true;
        }
        src_ivs.emplace_back(s0, s0 + wc.size);
        dst_ivs.emplace_back(d0, d0 + wc.size);
    }
    auto merge_union = [](std::vector<std::pair<uint64_t, uint64_t>>& ivs) {
        std::sort(ivs.begin(), ivs.end());
        size_t out = 0u;
        for (size_t k = 0u; k < ivs.size(); ++k) {
            if (out == 0u || ivs[k].first > ivs[out - 1u].second) {
                ivs[out++] = ivs[k];
            } else if (ivs[k].second > ivs[out - 1u].second) {
                ivs[out - 1u].second = ivs[k].second;
            }
        }
        ivs.resize(out);
    };
    merge_union(src_ivs);
    merge_union(dst_ivs);
    size_t i = 0u;
    size_t j = 0u;
    while (i < src_ivs.size() && j < dst_ivs.size()) {
        if (src_ivs[i].first < dst_ivs[j].second && dst_ivs[j].first < src_ivs[i].second) {
            return true;
        }
        if (src_ivs[i].second <= dst_ivs[j].first) {
            ++i;
        } else {
            ++j;
        }
    }
    return false;
}

[[nodiscard]] bool validate_indirect_span(
    uint64_t buf_size,
    uint64_t offset,
    uint32_t draw_count,
    uint32_t stride,
    uint64_t elem_bytes,
    bool always_require_stride = false) noexcept {
    if ((offset % 4ULL) != 0ULL || offset > buf_size) {
        return false;
    }
    if (always_require_stride && (stride < elem_bytes || (stride % 4u) != 0u)) {
        return false;
    }
    if (draw_count == 0u) {
        return true;
    }
    if (draw_count == 1u) {
        return elem_bytes <= buf_size - offset;
    }
    if (stride < elem_bytes || (stride % 4u) != 0u) {
        return false;
    }
    uint64_t step_span = 0ULL;
    if (!checked_mul_u64(static_cast<uint64_t>(draw_count - 1u), static_cast<uint64_t>(stride), step_span)) {
        return false;
    }
    if (step_span > std::numeric_limits<uint64_t>::max() - elem_bytes) {
        return false;
    }
    const uint64_t total_span = step_span + elem_bytes;
    return total_span <= buf_size - offset;
}

[[nodiscard]] bool validate_buffer_image_copy_span(
    const VulkanResourceTable::ImageEntry& img,
    uint32_t buffer_view_format,
    uint64_t buf_size,
    const vk_wire::WireBufferImageCopy& wr) noexcept;

[[nodiscard]] constexpr bool checked_add_u64(uint64_t a, uint64_t b, uint64_t& out) noexcept {
    if (a > std::numeric_limits<uint64_t>::max() - b) {
        out = 0ULL;
        return false;
    }
    out = a + b;
    return true;
}

struct TexelBlockLayout {
    uint32_t width = 1u;
    uint32_t height = 1u;
    uint32_t bytes = 0u;
};

[[nodiscard]] TexelBlockLayout resolve_texel_block_layout(
    uint32_t format,
    uint32_t aspect_mask) noexcept {
    const bool has_depth = (aspect_mask & VK_IMAGE_ASPECT_DEPTH_BIT) != 0u;
    const bool has_stencil = (aspect_mask & VK_IMAGE_ASPECT_STENCIL_BIT) != 0u;
    if (has_depth && has_stencil) {
        return {};
    }
    if (has_stencil) {
        switch (static_cast<VkFormat>(format)) {
            case VK_FORMAT_S8_UINT:
            case VK_FORMAT_D16_UNORM_S8_UINT:
            case VK_FORMAT_D24_UNORM_S8_UINT:
            case VK_FORMAT_D32_SFLOAT_S8_UINT:
                return {1u, 1u, 1u};
            default:
                return {};
        }
    }
    if (has_depth) {
        switch (static_cast<VkFormat>(format)) {
            case VK_FORMAT_D16_UNORM:
            case VK_FORMAT_D16_UNORM_S8_UINT:
                return {1u, 1u, 2u};
            case VK_FORMAT_X8_D24_UNORM_PACK32:
            case VK_FORMAT_D24_UNORM_S8_UINT:
            case VK_FORMAT_D32_SFLOAT:
            case VK_FORMAT_D32_SFLOAT_S8_UINT:
                return {1u, 1u, 4u};
            default:
                return {};
        }
    }
    if ((aspect_mask & VK_IMAGE_ASPECT_COLOR_BIT) == 0u) {
        return {};
    }

    switch (format) {
        case VK_FORMAT_R4G4_UNORM_PACK8:
        case VK_FORMAT_R8_UNORM:
        case VK_FORMAT_R8_SNORM:
        case VK_FORMAT_R8_USCALED:
        case VK_FORMAT_R8_SSCALED:
        case VK_FORMAT_R8_UINT:
        case VK_FORMAT_R8_SINT:
        case VK_FORMAT_R8_SRGB:
        case 1000470001u: // VK_FORMAT_A8_UNORM_KHR
            return {1u, 1u, 1u};

        case VK_FORMAT_R4G4B4A4_UNORM_PACK16:
        case VK_FORMAT_B4G4R4A4_UNORM_PACK16:
        case VK_FORMAT_R5G6B5_UNORM_PACK16:
        case VK_FORMAT_B5G6R5_UNORM_PACK16:
        case VK_FORMAT_R5G5B5A1_UNORM_PACK16:
        case VK_FORMAT_B5G5R5A1_UNORM_PACK16:
        case VK_FORMAT_A1R5G5B5_UNORM_PACK16:
        case VK_FORMAT_R8G8_UNORM:
        case VK_FORMAT_R8G8_SNORM:
        case VK_FORMAT_R8G8_USCALED:
        case VK_FORMAT_R8G8_SSCALED:
        case VK_FORMAT_R8G8_UINT:
        case VK_FORMAT_R8G8_SINT:
        case VK_FORMAT_R8G8_SRGB:
        case VK_FORMAT_R16_UNORM:
        case VK_FORMAT_R16_SNORM:
        case VK_FORMAT_R16_USCALED:
        case VK_FORMAT_R16_SSCALED:
        case VK_FORMAT_R16_UINT:
        case VK_FORMAT_R16_SINT:
        case VK_FORMAT_R16_SFLOAT:
        case 1000340000u: // VK_FORMAT_A4R4G4B4_UNORM_PACK16
        case 1000340001u: // VK_FORMAT_A4B4G4R4_UNORM_PACK16
        case 1000470000u: // VK_FORMAT_A1B5G5R5_UNORM_PACK16_KHR
            return {1u, 1u, 2u};

        case VK_FORMAT_R8G8B8_UNORM:
        case VK_FORMAT_R8G8B8_SNORM:
        case VK_FORMAT_R8G8B8_USCALED:
        case VK_FORMAT_R8G8B8_SSCALED:
        case VK_FORMAT_R8G8B8_UINT:
        case VK_FORMAT_R8G8B8_SINT:
        case VK_FORMAT_R8G8B8_SRGB:
        case VK_FORMAT_B8G8R8_UNORM:
        case VK_FORMAT_B8G8R8_SNORM:
        case VK_FORMAT_B8G8R8_USCALED:
        case VK_FORMAT_B8G8R8_SSCALED:
        case VK_FORMAT_B8G8R8_UINT:
        case VK_FORMAT_B8G8R8_SINT:
        case VK_FORMAT_B8G8R8_SRGB:
            return {1u, 1u, 3u};

        case VK_FORMAT_R8G8B8A8_UNORM:
        case VK_FORMAT_R8G8B8A8_SNORM:
        case VK_FORMAT_R8G8B8A8_USCALED:
        case VK_FORMAT_R8G8B8A8_SSCALED:
        case VK_FORMAT_R8G8B8A8_UINT:
        case VK_FORMAT_R8G8B8A8_SINT:
        case VK_FORMAT_R8G8B8A8_SRGB:
        case VK_FORMAT_B8G8R8A8_UNORM:
        case VK_FORMAT_B8G8R8A8_SNORM:
        case VK_FORMAT_B8G8R8A8_USCALED:
        case VK_FORMAT_B8G8R8A8_SSCALED:
        case VK_FORMAT_B8G8R8A8_UINT:
        case VK_FORMAT_B8G8R8A8_SINT:
        case VK_FORMAT_B8G8R8A8_SRGB:
        case VK_FORMAT_A8B8G8R8_UNORM_PACK32:
        case VK_FORMAT_A8B8G8R8_SNORM_PACK32:
        case VK_FORMAT_A8B8G8R8_USCALED_PACK32:
        case VK_FORMAT_A8B8G8R8_SSCALED_PACK32:
        case VK_FORMAT_A8B8G8R8_UINT_PACK32:
        case VK_FORMAT_A8B8G8R8_SINT_PACK32:
        case VK_FORMAT_A8B8G8R8_SRGB_PACK32:
        case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
        case VK_FORMAT_A2R10G10B10_SNORM_PACK32:
        case VK_FORMAT_A2R10G10B10_USCALED_PACK32:
        case VK_FORMAT_A2R10G10B10_SSCALED_PACK32:
        case VK_FORMAT_A2R10G10B10_UINT_PACK32:
        case VK_FORMAT_A2R10G10B10_SINT_PACK32:
        case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
        case VK_FORMAT_A2B10G10R10_SNORM_PACK32:
        case VK_FORMAT_A2B10G10R10_USCALED_PACK32:
        case VK_FORMAT_A2B10G10R10_SSCALED_PACK32:
        case VK_FORMAT_A2B10G10R10_UINT_PACK32:
        case VK_FORMAT_A2B10G10R10_SINT_PACK32:
        case VK_FORMAT_R16G16_UNORM:
        case VK_FORMAT_R16G16_SNORM:
        case VK_FORMAT_R16G16_USCALED:
        case VK_FORMAT_R16G16_SSCALED:
        case VK_FORMAT_R16G16_UINT:
        case VK_FORMAT_R16G16_SINT:
        case VK_FORMAT_R16G16_SFLOAT:
        case VK_FORMAT_R32_UINT:
        case VK_FORMAT_R32_SINT:
        case VK_FORMAT_R32_SFLOAT:
        case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
        case VK_FORMAT_E5B9G9R9_UFLOAT_PACK32:
            return {1u, 1u, 4u};

        case VK_FORMAT_R16G16B16_UNORM:
        case VK_FORMAT_R16G16B16_SNORM:
        case VK_FORMAT_R16G16B16_USCALED:
        case VK_FORMAT_R16G16B16_SSCALED:
        case VK_FORMAT_R16G16B16_UINT:
        case VK_FORMAT_R16G16B16_SINT:
        case VK_FORMAT_R16G16B16_SFLOAT:
            return {1u, 1u, 6u};

        case VK_FORMAT_R16G16B16A16_UNORM:
        case VK_FORMAT_R16G16B16A16_SNORM:
        case VK_FORMAT_R16G16B16A16_USCALED:
        case VK_FORMAT_R16G16B16A16_SSCALED:
        case VK_FORMAT_R16G16B16A16_UINT:
        case VK_FORMAT_R16G16B16A16_SINT:
        case VK_FORMAT_R16G16B16A16_SFLOAT:
        case VK_FORMAT_R32G32_UINT:
        case VK_FORMAT_R32G32_SINT:
        case VK_FORMAT_R32G32_SFLOAT:
        case VK_FORMAT_R64_UINT:
        case VK_FORMAT_R64_SINT:
        case VK_FORMAT_R64_SFLOAT:
            return {1u, 1u, 8u};

        case VK_FORMAT_R32G32B32_UINT:
        case VK_FORMAT_R32G32B32_SINT:
        case VK_FORMAT_R32G32B32_SFLOAT:
            return {1u, 1u, 12u};

        case VK_FORMAT_R32G32B32A32_UINT:
        case VK_FORMAT_R32G32B32A32_SINT:
        case VK_FORMAT_R32G32B32A32_SFLOAT:
        case VK_FORMAT_R64G64_UINT:
        case VK_FORMAT_R64G64_SINT:
        case VK_FORMAT_R64G64_SFLOAT:
            return {1u, 1u, 16u};

        case VK_FORMAT_R64G64B64_UINT:
        case VK_FORMAT_R64G64B64_SINT:
        case VK_FORMAT_R64G64B64_SFLOAT:
            return {1u, 1u, 24u};

        case VK_FORMAT_R64G64B64A64_UINT:
        case VK_FORMAT_R64G64B64A64_SINT:
        case VK_FORMAT_R64G64B64A64_SFLOAT:
            return {1u, 1u, 32u};

        case VK_FORMAT_BC1_RGB_UNORM_BLOCK:
        case VK_FORMAT_BC1_RGB_SRGB_BLOCK:
        case VK_FORMAT_BC1_RGBA_UNORM_BLOCK:
        case VK_FORMAT_BC1_RGBA_SRGB_BLOCK:
        case VK_FORMAT_BC4_UNORM_BLOCK:
        case VK_FORMAT_BC4_SNORM_BLOCK:
        case VK_FORMAT_ETC2_R8G8B8_UNORM_BLOCK:
        case VK_FORMAT_ETC2_R8G8B8_SRGB_BLOCK:
        case VK_FORMAT_ETC2_R8G8B8A1_UNORM_BLOCK:
        case VK_FORMAT_ETC2_R8G8B8A1_SRGB_BLOCK:
        case VK_FORMAT_EAC_R11_UNORM_BLOCK:
        case VK_FORMAT_EAC_R11_SNORM_BLOCK:
            return {4u, 4u, 8u};

        case VK_FORMAT_BC2_UNORM_BLOCK:
        case VK_FORMAT_BC2_SRGB_BLOCK:
        case VK_FORMAT_BC3_UNORM_BLOCK:
        case VK_FORMAT_BC3_SRGB_BLOCK:
        case VK_FORMAT_BC5_UNORM_BLOCK:
        case VK_FORMAT_BC5_SNORM_BLOCK:
        case VK_FORMAT_BC6H_UFLOAT_BLOCK:
        case VK_FORMAT_BC6H_SFLOAT_BLOCK:
        case VK_FORMAT_BC7_UNORM_BLOCK:
        case VK_FORMAT_BC7_SRGB_BLOCK:
        case VK_FORMAT_ETC2_R8G8B8A8_UNORM_BLOCK:
        case VK_FORMAT_ETC2_R8G8B8A8_SRGB_BLOCK:
        case VK_FORMAT_EAC_R11G11_UNORM_BLOCK:
        case VK_FORMAT_EAC_R11G11_SNORM_BLOCK:
        case VK_FORMAT_ASTC_4x4_UNORM_BLOCK:
        case VK_FORMAT_ASTC_4x4_SRGB_BLOCK:
        case 1000066000u: // VK_FORMAT_ASTC_4x4_SFLOAT_BLOCK
            return {4u, 4u, 16u};

        case VK_FORMAT_ASTC_5x4_UNORM_BLOCK:
        case VK_FORMAT_ASTC_5x4_SRGB_BLOCK:
        case 1000066001u:
            return {5u, 4u, 16u};
        case VK_FORMAT_ASTC_5x5_UNORM_BLOCK:
        case VK_FORMAT_ASTC_5x5_SRGB_BLOCK:
        case 1000066002u:
            return {5u, 5u, 16u};
        case VK_FORMAT_ASTC_6x5_UNORM_BLOCK:
        case VK_FORMAT_ASTC_6x5_SRGB_BLOCK:
        case 1000066003u:
            return {6u, 5u, 16u};
        case VK_FORMAT_ASTC_6x6_UNORM_BLOCK:
        case VK_FORMAT_ASTC_6x6_SRGB_BLOCK:
        case 1000066004u:
            return {6u, 6u, 16u};
        case VK_FORMAT_ASTC_8x5_UNORM_BLOCK:
        case VK_FORMAT_ASTC_8x5_SRGB_BLOCK:
        case 1000066005u:
            return {8u, 5u, 16u};
        case VK_FORMAT_ASTC_8x6_UNORM_BLOCK:
        case VK_FORMAT_ASTC_8x6_SRGB_BLOCK:
        case 1000066006u:
            return {8u, 6u, 16u};
        case VK_FORMAT_ASTC_8x8_UNORM_BLOCK:
        case VK_FORMAT_ASTC_8x8_SRGB_BLOCK:
        case 1000066007u:
            return {8u, 8u, 16u};
        case VK_FORMAT_ASTC_10x5_UNORM_BLOCK:
        case VK_FORMAT_ASTC_10x5_SRGB_BLOCK:
        case 1000066008u:
            return {10u, 5u, 16u};
        case VK_FORMAT_ASTC_10x6_UNORM_BLOCK:
        case VK_FORMAT_ASTC_10x6_SRGB_BLOCK:
        case 1000066009u:
            return {10u, 6u, 16u};
        case VK_FORMAT_ASTC_10x8_UNORM_BLOCK:
        case VK_FORMAT_ASTC_10x8_SRGB_BLOCK:
        case 1000066010u:
            return {10u, 8u, 16u};
        case VK_FORMAT_ASTC_10x10_UNORM_BLOCK:
        case VK_FORMAT_ASTC_10x10_SRGB_BLOCK:
        case 1000066011u:
            return {10u, 10u, 16u};
        case VK_FORMAT_ASTC_12x10_UNORM_BLOCK:
        case VK_FORMAT_ASTC_12x10_SRGB_BLOCK:
        case 1000066012u:
            return {12u, 10u, 16u};
        case VK_FORMAT_ASTC_12x12_UNORM_BLOCK:
        case VK_FORMAT_ASTC_12x12_SRGB_BLOCK:
        case 1000066013u:
            return {12u, 12u, 16u};
        default:
            return {};
    }
}

[[nodiscard]] uint32_t allowed_image_aspect_mask(uint32_t fmt) noexcept {
    if (fmt == 0u) {
        return static_cast<uint32_t>(
            VK_IMAGE_ASPECT_COLOR_BIT | VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);
    }
    if (is_depth_only_vk_format(fmt)) {
        return static_cast<uint32_t>(VK_IMAGE_ASPECT_DEPTH_BIT);
    }
    if (is_stencil_only_vk_format(fmt)) {
        return static_cast<uint32_t>(VK_IMAGE_ASPECT_STENCIL_BIT);
    }
    if (is_depth_stencil_combined_vk_format(fmt)) {
        return static_cast<uint32_t>(VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);
    }
    return static_cast<uint32_t>(VK_IMAGE_ASPECT_COLOR_BIT);
}

[[nodiscard]] bool validate_image_subresource_range(
    const VulkanResourceTable::ImageEntry& img,
    const vk_wire::WireImageSubresourceRange& range) noexcept {
    const uint32_t allowed = allowed_image_aspect_mask(img.host_format);
    if (range.aspect_mask == 0u ||
        (range.aspect_mask & ~allowed) != 0u ||
        range.base_mip_level >= img.mip_levels ||
        range.base_array_layer >= img.array_layers) {
        return false;
    }
    if (range.level_count != VK_REMAINING_MIP_LEVELS &&
        (range.level_count == 0u || range.level_count > img.mip_levels - range.base_mip_level)) {
        return false;
    }
    if (range.layer_count != VK_REMAINING_ARRAY_LAYERS &&
        (range.layer_count == 0u || range.layer_count > img.array_layers - range.base_array_layer)) {
        return false;
    }
    return true;
}

[[nodiscard]] bool validate_image_subresource_layers(
    const VulkanResourceTable::ImageEntry& img,
    const vk_wire::WireImageSubresourceLayers& sub) noexcept {
    const uint32_t allowed = allowed_image_aspect_mask(img.host_format);
    if (sub.aspect_mask == 0u ||
        (sub.aspect_mask & ~allowed) != 0u ||
        sub.mip_level >= img.mip_levels ||
        sub.base_array_layer >= img.array_layers ||
        sub.layer_count == 0u ||
        sub.layer_count > img.array_layers - sub.base_array_layer) {
        return false;
    }
    return true;
}

[[nodiscard]] bool validate_image_subresource_extent(
    const VulkanResourceTable::ImageEntry& img,
    const vk_wire::WireImageSubresourceLayers& sub,
    const vk_wire::WireOffset3D& offset,
    const vk_wire::WireExtent3D& extent) noexcept {
    if (!validate_image_subresource_layers(img, sub)) {
        return false;
    }
    if (offset.x < 0 || offset.y < 0 || offset.z < 0 ||
        extent.width == 0u || extent.height == 0u || extent.depth == 0u) {
        return false;
    }
    const uint32_t mip_w = std::max(1u, img.width >> sub.mip_level);
    const uint32_t mip_h = std::max(1u, img.height >> sub.mip_level);
    const uint32_t mip_d = std::max(1u, img.depth >> sub.mip_level);
    const auto ox = static_cast<uint32_t>(offset.x);
    const auto oy = static_cast<uint32_t>(offset.y);
    const auto oz = static_cast<uint32_t>(offset.z);
    return ox <= mip_w && extent.width <= mip_w - ox &&
           oy <= mip_h && extent.height <= mip_h - oy &&
           oz <= mip_d && extent.depth <= mip_d - oz;
}

[[nodiscard]] bool validate_buffer_image_copy_span(
    const VulkanResourceTable::ImageEntry& img,
    uint32_t buffer_view_format,
    uint64_t buf_size,
    const vk_wire::WireBufferImageCopy& wr) noexcept {
    const uint32_t am = wr.image_subresource.aspect_mask;
    if (!validate_image_subresource_extent(
            img, wr.image_subresource, wr.image_offset, wr.image_extent) ||
        (am & (am - 1u)) != 0u ||
        img.samples != static_cast<uint32_t>(VK_SAMPLE_COUNT_1_BIT) ||
        wr.buffer_offset >= buf_size ||
        (wr.buffer_row_length != 0u && wr.buffer_row_length < wr.image_extent.width) ||
        (wr.buffer_image_height != 0u && wr.buffer_image_height < wr.image_extent.height)) {
        return false;
    }
    const TexelBlockLayout blk =
        resolve_texel_block_layout(buffer_view_format, wr.image_subresource.aspect_mask);
    if (blk.bytes == 0u) {
        return false;
    }
    if ((am & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) != 0u) {
        if ((wr.buffer_offset % 4ULL) != 0ULL) {
            return false;
        }
    } else if ((wr.buffer_offset % static_cast<uint64_t>(blk.bytes)) != 0ULL) {
        return false;
    }
    const uint32_t layer_count =
        (wr.image_subresource.layer_count == VK_REMAINING_ARRAY_LAYERS)
            ? (img.array_layers - wr.image_subresource.base_array_layer)
            : wr.image_subresource.layer_count;
    uint64_t total_slices = 0ULL;
    if (!checked_mul_u64(layer_count, wr.image_extent.depth, total_slices) || total_slices == 0ULL) {
        return false;
    }
    const uint64_t row_texels = (wr.buffer_row_length != 0u)
                                    ? static_cast<uint64_t>(wr.buffer_row_length)
                                    : static_cast<uint64_t>(wr.image_extent.width);
    const uint64_t img_rows = (wr.buffer_image_height != 0u)
                                  ? static_cast<uint64_t>(wr.buffer_image_height)
                                  : static_cast<uint64_t>(wr.image_extent.height);
    const uint64_t ext_blocks_x =
        (static_cast<uint64_t>(wr.image_extent.width) + blk.width - 1ULL) / blk.width;
    const uint64_t ext_blocks_y =
        (static_cast<uint64_t>(wr.image_extent.height) + blk.height - 1ULL) / blk.height;
    const uint64_t row_blocks_stride = (row_texels + blk.width - 1ULL) / blk.width;
    const uint64_t img_blocks_h_stride = (img_rows + blk.height - 1ULL) / blk.height;

    uint64_t row_stride_bytes = 0ULL;
    uint64_t slice_stride_bytes = 0ULL;
    uint64_t tight_row_bytes = 0ULL;
    uint64_t last_slice_off = 0ULL;
    uint64_t last_row_off = 0ULL;
    uint64_t tail_plus_row = 0ULL;
    uint64_t required_bytes = 0ULL;
    if (!checked_mul_u64(row_blocks_stride, blk.bytes, row_stride_bytes) ||
        !checked_mul_u64(img_blocks_h_stride, row_stride_bytes, slice_stride_bytes) ||
        !checked_mul_u64(ext_blocks_x, blk.bytes, tight_row_bytes) ||
        !checked_mul_u64(total_slices - 1ULL, slice_stride_bytes, last_slice_off) ||
        !checked_mul_u64(ext_blocks_y - 1ULL, row_stride_bytes, last_row_off) ||
        !checked_add_u64(last_slice_off, last_row_off, tail_plus_row) ||
        !checked_add_u64(tail_plus_row, tight_row_bytes, required_bytes)) {
        return false;
    }
    return required_bytes <= (buf_size - wr.buffer_offset);
}

[[nodiscard]] bool validate_image_blit_bounds(
    const VulkanResourceTable::ImageEntry& img,
    const vk_wire::WireImageSubresourceLayers& sub,
    const vk_wire::WireOffset3D (&offsets)[2]) noexcept {
    if (!validate_image_subresource_layers(img, sub) ||
        img.samples != static_cast<uint32_t>(VK_SAMPLE_COUNT_1_BIT)) {
        return false;
    }
    if (img.image_type == static_cast<uint32_t>(VK_IMAGE_TYPE_1D)) {
        if (offsets[0].y != 0 || offsets[1].y != 1 ||
            offsets[0].z != 0 || offsets[1].z != 1) {
            return false;
        }
    } else if (img.image_type == static_cast<uint32_t>(VK_IMAGE_TYPE_2D)) {
        if (offsets[0].z != 0 || offsets[1].z != 1) {
            return false;
        }
    } else if (img.image_type == static_cast<uint32_t>(VK_IMAGE_TYPE_3D)) {
        if (sub.base_array_layer != 0u || sub.layer_count != 1u) {
            return false;
        }
    }
    const uint32_t mip_w = std::max(1u, img.width >> sub.mip_level);
    const uint32_t mip_h = std::max(1u, img.height >> sub.mip_level);
    const uint32_t mip_d = std::max(1u, img.depth >> sub.mip_level);
    for (const auto& o : offsets) {
        if (o.x < 0 || o.y < 0 || o.z < 0 ||
            static_cast<uint32_t>(o.x) > mip_w ||
            static_cast<uint32_t>(o.y) > mip_h ||
            static_cast<uint32_t>(o.z) > mip_d) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] uint32_t blit_format_numeric_class(uint32_t fmt) noexcept {
    if (is_depth_or_stencil_vk_format(fmt)) {
        return 3u;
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
        case VK_FORMAT_R64_UINT:
        case VK_FORMAT_R64G64_UINT:
        case VK_FORMAT_R64G64B64_UINT:
        case VK_FORMAT_R64G64B64A64_UINT:
            return 1u; // unsigned int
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
        case VK_FORMAT_R64_SINT:
        case VK_FORMAT_R64G64_SINT:
        case VK_FORMAT_R64G64B64_SINT:
        case VK_FORMAT_R64G64B64A64_SINT:
            return 2u; // signed int
        default:
            return 0u; // float / normalized / scaled / sRGB
    }
}

[[nodiscard]] bool image_supports_format_feature(
    const VulkanHostServices& svc,
    const VulkanResourceTable::ImageEntry& img,
    VkFormatFeatureFlags req_bit) noexcept {
    if (svc.physical_device == VK_NULL_HANDLE ||
        svc.vk->vkGetPhysicalDeviceFormatProperties == nullptr) {
        return true;
    }
    VkFormatProperties fp{};
    svc.vk->vkGetPhysicalDeviceFormatProperties(
        svc.physical_device, static_cast<VkFormat>(img.host_format), &fp);
    const VkFormatFeatureFlags feats =
        (img.tiling == static_cast<uint32_t>(VK_IMAGE_TILING_LINEAR))
            ? fp.linearTilingFeatures
            : fp.optimalTilingFeatures;
    return (feats & req_bit) == req_bit;
}

using RecordedResources = VulkanResourceTable::RecordedResources;
using RecordedResource = VulkanResourceTable::RecordedResource;
using RecordedResourceType = VulkanResourceTable::RecordedResourceType;

[[nodiscard]] VkResult lookup_usable_buffer(
    VulkanResourceTable& table,
    uint64_t id,
    const VulkanResourceTable::BufferEntry*& out_buf,
    RecordedResources* resources = nullptr) {
    out_buf = table.find_buffer(id);
    if (out_buf == nullptr || out_buf->handle == VK_NULL_HANDLE) {
        return VK_ERROR_UNKNOWN;
    }
    if (out_buf->pending_destroy) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (out_buf->bound_memory_id != 0ULL) {
        const auto* mem = table.find_memory(out_buf->bound_memory_id);
        if (!VulkanResourceTable::is_memory_usable(mem)) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
    } else if (table.services().physical_device != VK_NULL_HANDLE) {
        // Non-sparse VkBuffer must be bound to live VkDeviceMemory before command/descriptor use
        // (e.g. VUID-vkCmdFillBuffer-dstBuffer-00031 and sibling unbound-buffer VUIDs).
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (resources != nullptr) {
        resources->try_emplace(id, RecordedResource{RecordedResourceType::Buffer});
    }
    return VK_SUCCESS;
}

[[nodiscard]] VkResult lookup_usable_image(
    VulkanResourceTable& table,
    uint64_t id,
    const VulkanResourceTable::ImageEntry*& out_img,
    RecordedResources* resources = nullptr) {
    out_img = table.find_image(id);
    if (out_img == nullptr || out_img->handle == VK_NULL_HANDLE) {
        return VK_ERROR_UNKNOWN;
    }
    if (out_img->pending_destroy) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (out_img->bound_memory_id != 0ULL) {
        const auto* mem = table.find_memory(out_img->bound_memory_id);
        if (!VulkanResourceTable::is_memory_usable(mem)) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
    } else if (!out_img->is_swapchain_image &&
               table.services().physical_device != VK_NULL_HANDLE) {
        // Non-sparse, non-swapchain VkImage must be bound to live VkDeviceMemory before command use.
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (resources != nullptr) {
        resources->try_emplace(id, RecordedResource{RecordedResourceType::Image});
    }
    return VK_SUCCESS;
}

[[nodiscard]] VkResult lookup_usable_image_view(
    VulkanResourceTable& table,
    uint64_t id,
    const VulkanResourceTable::ImageViewEntry*& out_iv,
    RecordedResources* resources = nullptr) {
    out_iv = table.find_image_view(id);
    if (out_iv == nullptr || out_iv->handle == VK_NULL_HANDLE) {
        return VK_ERROR_UNKNOWN;
    }
    if (out_iv->pending_destroy) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    const VulkanResourceTable::ImageEntry* parent_img = nullptr;
    if (out_iv->image_id != 0ULL) {
        const VkResult ir = lookup_usable_image(table, out_iv->image_id, parent_img);
        if (ir != VK_SUCCESS) {
            return ir;
        }
    }
    if (resources != nullptr) {
        resources->try_emplace(id, RecordedResource{RecordedResourceType::ImageView});
    }
    return VK_SUCCESS;
}

template <typename Entry>
[[nodiscard]] bool has_live_handle(const Entry* entry) noexcept {
    return entry != nullptr && entry->handle != VK_NULL_HANDLE;
}

[[nodiscard]] bool descriptor_resources_live(
    VulkanResourceTable& table,
    const VulkanResourceTable::DescriptorSetEntry& set,
    std::unordered_set<uint64_t>* swapchain_images = nullptr) {
    if (set.layout_def && !table.immutable_samplers_live(set.layout_def->bindings)) {
        return false;
    }
    for (const auto& [slot, refs] : set.slots) {
        if (refs.sampler_id != 0ULL && !has_live_handle(table.find_sampler(refs.sampler_id))) {
            return false;
        }
        if (refs.image_view_id != 0ULL) {
            const VulkanResourceTable::ImageViewEntry* view = nullptr;
            if (lookup_usable_image_view(table, refs.image_view_id, view) != VK_SUCCESS) {
                return false;
            }
            if (swapchain_images != nullptr) {
                const auto* image = table.find_image(view->image_id);
                if (image != nullptr && image->is_swapchain_image) {
                    swapchain_images->insert(view->image_id);
                }
            }
        }
        if (refs.buffer_id != 0ULL) {
            const VulkanResourceTable::BufferEntry* buffer = nullptr;
            if (lookup_usable_buffer(table, refs.buffer_id, buffer) != VK_SUCCESS) {
                return false;
            }
        }
        if (refs.buffer_view_id != 0ULL) {
            const auto* view = table.find_buffer_view(refs.buffer_view_id);
            const VulkanResourceTable::BufferEntry* buffer = nullptr;
            if (!has_live_handle(view) ||
                lookup_usable_buffer(table, view->buffer_id, buffer) != VK_SUCCESS) {
                return false;
            }
        }
    }
    return true;
}

[[nodiscard]] bool recorded_resources_live(
    VulkanResourceTable& table, const RecordedResources& resources) {
    for (const auto& [id, resource] : resources) {
        switch (resource.type) {
            case RecordedResourceType::Buffer: {
                const VulkanResourceTable::BufferEntry* entry = nullptr;
                if (lookup_usable_buffer(table, id, entry) != VK_SUCCESS) return false;
                break;
            }
            case RecordedResourceType::Image: {
                const VulkanResourceTable::ImageEntry* entry = nullptr;
                if (lookup_usable_image(table, id, entry) != VK_SUCCESS) return false;
                break;
            }
            case RecordedResourceType::ImageView: {
                const VulkanResourceTable::ImageViewEntry* entry = nullptr;
                if (lookup_usable_image_view(table, id, entry) != VK_SUCCESS) return false;
                break;
            }
            case RecordedResourceType::DescriptorSet: {
                const auto* set = table.find_descriptor_set(id);
                if (!has_live_handle(set) || set->update_generation != resource.descriptor_generation ||
                    !descriptor_resources_live(table, *set)) {
                    return false;
                }
                break;
            }
            case RecordedResourceType::Pipeline:
                if (!has_live_handle(table.find_pipeline(id))) return false;
                break;
            case RecordedResourceType::PipelineLayout:
                if (!has_live_handle(table.find_pipeline_layout(id))) return false;
                break;
            case RecordedResourceType::RenderPass:
                if (!has_live_handle(table.find_render_pass(id))) return false;
                break;
            case RecordedResourceType::Framebuffer: {
                const auto* framebuffer = table.find_framebuffer(id);
                if (!has_live_handle(framebuffer)) {
                    return false;
                }
                for (uint64_t view_id : framebuffer->view_ids) {
                    const VulkanResourceTable::ImageViewEntry* view = nullptr;
                    if (lookup_usable_image_view(table, view_id, view) != VK_SUCCESS) {
                        return false;
                    }
                }
                break;
            }
            case RecordedResourceType::Event:
                if (!has_live_handle(table.find_event(id))) return false;
                break;
            case RecordedResourceType::QueryPool:
                if (!has_live_handle(table.find_query_pool(id))) return false;
                break;
        }
    }
    return true;
}

[[nodiscard]] VkResult read_dependency_v1_arrays(
    VulkanResourceTable& table,
    VkWireReader& reader,
    uint32_t src_stage,
    uint32_t dst_stage,
    RecordedResources& resources,
    std::unordered_set<uint64_t>& touched_sc_set,
    std::unordered_map<uint64_t, uint32_t>& sc_exit_layouts,
    CbImageLayoutTracker& cb_layouts,
    std::vector<VkMemoryBarrier>& out_mems,
    std::vector<VkBufferMemoryBarrier>& out_bufs,
    std::vector<VkImageMemoryBarrier>& out_imgs) {
    std::vector<vk_wire::WireMemoryBarrier> wm;
    std::vector<vk_wire::WireBufferMemoryBarrier> wb;
    std::vector<vk_wire::WireImageMemoryBarrier> wi;
    if (!reader.read_array(wm, kMaxWireArray) ||
        !reader.read_array(wb, kMaxWireArray) ||
        !reader.read_array(wi, kMaxWireArray)) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    const auto& svc = table.services();
    const bool separate_ds =
        (svc.host_caps.vk12_feature_bits & kVk12FeatSeparateDepthStencilLayouts) != 0ULL;
    if (!validate_stage_access_v1(src_stage, 0u, svc) ||
        !validate_stage_access_v1(dst_stage, 0u, svc)) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    out_mems.clear();
    out_mems.reserve(wm.size());
    for (const auto& m : wm) {
        if (!validate_stage_access_v1(src_stage, m.src_access_mask, svc) ||
            !validate_stage_access_v1(dst_stage, m.dst_access_mask, svc)) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        VkMemoryBarrier b{};
        b.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
        b.srcAccessMask = static_cast<VkAccessFlags>(m.src_access_mask);
        b.dstAccessMask = static_cast<VkAccessFlags>(m.dst_access_mask);
        out_mems.push_back(b);
    }
    out_bufs.clear();
    out_bufs.reserve(wb.size());
    for (const auto& b_wire : wb) {
        if (!validate_stage_access_v1(src_stage, b_wire.src_access_mask, svc) ||
            !validate_stage_access_v1(dst_stage, b_wire.dst_access_mask, svc) ||
            !validate_guest_barrier_qfs(b_wire.src_queue_family, b_wire.dst_queue_family)) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        const VulkanResourceTable::BufferEntry* buf = nullptr;
        if (const VkResult br = lookup_usable_buffer(table, b_wire.buffer_id, buf, &resources); br != VK_SUCCESS) {
            return br;
        }
        if (!validate_buffer_span(buf->size, b_wire.offset, b_wire.size, /*allow_whole_size=*/true)) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        VkBufferMemoryBarrier b{};
        b.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
        b.srcAccessMask = static_cast<VkAccessFlags>(b_wire.src_access_mask);
        b.dstAccessMask = static_cast<VkAccessFlags>(b_wire.dst_access_mask);
        b.srcQueueFamilyIndex = translate_guest_qf(b_wire.src_queue_family, svc);
        b.dstQueueFamilyIndex = translate_guest_qf(b_wire.dst_queue_family, svc);
        b.buffer = buf->handle;
        b.offset = b_wire.offset;
        b.size = b_wire.size;
        out_bufs.push_back(b);
    }
    out_imgs.clear();
    out_imgs.reserve(wi.size());
    for (const auto& i_wire : wi) {
        if (!validate_stage_access_v1(src_stage, i_wire.src_access_mask, svc) ||
            !validate_stage_access_v1(dst_stage, i_wire.dst_access_mask, svc) ||
            !validate_guest_barrier_qfs(i_wire.src_queue_family, i_wire.dst_queue_family)) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        const VulkanResourceTable::ImageEntry* img = nullptr;
        if (const VkResult ir = lookup_usable_image(table, i_wire.image_id, img, &resources); ir != VK_SUCCESS) {
            return ir;
        }
        if (!is_valid_image_layout(i_wire.old_layout) ||
            !is_valid_image_layout(i_wire.new_layout) ||
            !validate_image_subresource_range(*img, i_wire.subresource_range) ||
            !validate_barrier_aspect_for_format(
                i_wire.subresource_range.aspect_mask, img->host_format, separate_ds)) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        const uint32_t new_layout = sanitize_guest_image_layout(i_wire.new_layout);
        const uint32_t old_layout = sanitize_guest_image_layout(i_wire.old_layout);
        if (new_layout == static_cast<uint32_t>(VK_IMAGE_LAYOUT_UNDEFINED) ||
            new_layout == static_cast<uint32_t>(VK_IMAGE_LAYOUT_PREINITIALIZED) ||
            !is_layout_compatible_with_format(old_layout, img->host_format, separate_ds) ||
            !is_layout_compatible_with_format(new_layout, img->host_format, separate_ds) ||
            !is_layout_compatible_with_usage(old_layout, img->usage) ||
            !is_layout_compatible_with_usage(new_layout, img->usage)) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        if (!cb_layouts.check_and_transition(
                i_wire.image_id, *img,
                i_wire.subresource_range.aspect_mask,
                i_wire.subresource_range.base_mip_level,
                i_wire.subresource_range.level_count,
                i_wire.subresource_range.base_array_layer,
                i_wire.subresource_range.layer_count,
                old_layout, new_layout)) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        if (img->is_swapchain_image) {
            touched_sc_set.insert(i_wire.image_id);
            sc_exit_layouts[i_wire.image_id] = new_layout;
        }
        VkImageMemoryBarrier b{};
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.srcAccessMask = static_cast<VkAccessFlags>(i_wire.src_access_mask);
        b.dstAccessMask = static_cast<VkAccessFlags>(i_wire.dst_access_mask);
        b.oldLayout = static_cast<VkImageLayout>(old_layout);
        b.newLayout = static_cast<VkImageLayout>(new_layout);
        b.srcQueueFamilyIndex = translate_guest_qf(i_wire.src_queue_family, svc);
        b.dstQueueFamilyIndex = translate_guest_qf(i_wire.dst_queue_family, svc);
        b.image = img->handle;
        b.subresourceRange = to_vk_subresource_range(i_wire.subresource_range);
        out_imgs.push_back(b);
    }
    return VK_SUCCESS;
}

struct DependencyV2Storage {
    std::vector<VkMemoryBarrier2> mems;
    std::vector<VkBufferMemoryBarrier2> bufs;
    std::vector<VkImageMemoryBarrier2> imgs;
    VkDependencyInfo dep{};
};

[[nodiscard]] VkResult read_dependency_v2(
    VulkanResourceTable& table,
    VkWireReader& reader,
    bool in_render_pass,
    RecordedResources& resources,
    std::unordered_set<uint64_t>& touched_sc_set,
    std::unordered_map<uint64_t, uint32_t>& sc_exit_layouts,
    CbImageLayoutTracker& cb_layouts,
    DependencyV2Storage& out,
    bool apply_layout_transitions = true) {
    uint32_t dep_flags = 0u;
    std::vector<vk_wire::WireMemoryBarrier2> wm;
    std::vector<vk_wire::WireBufferMemoryBarrier2> wb;
    std::vector<vk_wire::WireImageMemoryBarrier2> wi;
    if (!reader.read_pod(dep_flags) ||
        !validate_dep_flags(dep_flags, in_render_pass) ||
        !reader.read_array(wm, kMaxWireArray) ||
        !reader.read_array(wb, kMaxWireArray) ||
        !reader.read_array(wi, kMaxWireArray)) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    const auto& svc = table.services();
    const bool separate_ds =
        (svc.host_caps.vk12_feature_bits & kVk12FeatSeparateDepthStencilLayouts) != 0ULL;
    out.mems.clear();
    out.mems.reserve(wm.size());
    for (const auto& m : wm) {
        if (!validate_stage_access_v2(m.src_stage_mask, m.src_access_mask, svc) ||
            !validate_stage_access_v2(m.dst_stage_mask, m.dst_access_mask, svc)) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        VkMemoryBarrier2 b{};
        b.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2;
        b.srcStageMask = static_cast<VkPipelineStageFlags2>(m.src_stage_mask);
        b.srcAccessMask = static_cast<VkAccessFlags2>(m.src_access_mask);
        b.dstStageMask = static_cast<VkPipelineStageFlags2>(m.dst_stage_mask);
        b.dstAccessMask = static_cast<VkAccessFlags2>(m.dst_access_mask);
        out.mems.push_back(b);
    }
    out.bufs.clear();
    out.bufs.reserve(wb.size());
    for (const auto& b_wire : wb) {
        if (!validate_stage_access_v2(b_wire.src_stage_mask, b_wire.src_access_mask, svc) ||
            !validate_stage_access_v2(b_wire.dst_stage_mask, b_wire.dst_access_mask, svc) ||
            !validate_guest_barrier_qfs(b_wire.src_queue_family, b_wire.dst_queue_family)) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        const VulkanResourceTable::BufferEntry* buf = nullptr;
        if (const VkResult br = lookup_usable_buffer(table, b_wire.buffer_id, buf, &resources); br != VK_SUCCESS) {
            return br;
        }
        if (!validate_buffer_span(buf->size, b_wire.offset, b_wire.size, /*allow_whole_size=*/true)) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        VkBufferMemoryBarrier2 b{};
        b.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2;
        b.srcStageMask = static_cast<VkPipelineStageFlags2>(b_wire.src_stage_mask);
        b.srcAccessMask = static_cast<VkAccessFlags2>(b_wire.src_access_mask);
        b.dstStageMask = static_cast<VkPipelineStageFlags2>(b_wire.dst_stage_mask);
        b.dstAccessMask = static_cast<VkAccessFlags2>(b_wire.dst_access_mask);
        b.srcQueueFamilyIndex = translate_guest_qf(b_wire.src_queue_family, svc);
        b.dstQueueFamilyIndex = translate_guest_qf(b_wire.dst_queue_family, svc);
        b.buffer = buf->handle;
        b.offset = b_wire.offset;
        b.size = b_wire.size;
        out.bufs.push_back(b);
    }
    out.imgs.clear();
    out.imgs.reserve(wi.size());
    for (const auto& i_wire : wi) {
        if (!validate_stage_access_v2(i_wire.src_stage_mask, i_wire.src_access_mask, svc) ||
            !validate_stage_access_v2(i_wire.dst_stage_mask, i_wire.dst_access_mask, svc) ||
            !validate_guest_barrier_qfs(i_wire.src_queue_family, i_wire.dst_queue_family)) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        const VulkanResourceTable::ImageEntry* img = nullptr;
        if (const VkResult ir = lookup_usable_image(table, i_wire.image_id, img, &resources); ir != VK_SUCCESS) {
            return ir;
        }
        if (!is_valid_image_layout(i_wire.old_layout) ||
            !is_valid_image_layout(i_wire.new_layout) ||
            !validate_image_subresource_range(*img, i_wire.subresource_range) ||
            !validate_barrier_aspect_for_format(
                i_wire.subresource_range.aspect_mask, img->host_format, separate_ds)) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        const uint32_t old_layout = sanitize_guest_image_layout(i_wire.old_layout);
        const uint32_t new_layout = sanitize_guest_image_layout(i_wire.new_layout);
        if (new_layout == static_cast<uint32_t>(VK_IMAGE_LAYOUT_UNDEFINED) ||
            new_layout == static_cast<uint32_t>(VK_IMAGE_LAYOUT_PREINITIALIZED) ||
            !is_layout_compatible_with_format(old_layout, img->host_format, separate_ds) ||
            !is_layout_compatible_with_format(new_layout, img->host_format, separate_ds) ||
            !is_layout_compatible_with_usage(old_layout, img->usage) ||
            !is_layout_compatible_with_usage(new_layout, img->usage)) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        if (apply_layout_transitions) {
            if (!cb_layouts.check_and_transition(
                    i_wire.image_id, *img,
                    i_wire.subresource_range.aspect_mask,
                    i_wire.subresource_range.base_mip_level,
                    i_wire.subresource_range.level_count,
                    i_wire.subresource_range.base_array_layer,
                    i_wire.subresource_range.layer_count,
                    old_layout, new_layout)) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            if (img->is_swapchain_image) {
                touched_sc_set.insert(i_wire.image_id);
                sc_exit_layouts[i_wire.image_id] = new_layout;
            }
        }
        VkImageMemoryBarrier2 b{};
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        b.srcStageMask = static_cast<VkPipelineStageFlags2>(i_wire.src_stage_mask);
        b.srcAccessMask = static_cast<VkAccessFlags2>(i_wire.src_access_mask);
        b.dstStageMask = static_cast<VkPipelineStageFlags2>(i_wire.dst_stage_mask);
        b.dstAccessMask = static_cast<VkAccessFlags2>(i_wire.dst_access_mask);
        b.oldLayout = static_cast<VkImageLayout>(old_layout);
        b.newLayout = static_cast<VkImageLayout>(new_layout);
        b.srcQueueFamilyIndex = translate_guest_qf(i_wire.src_queue_family, svc);
        b.dstQueueFamilyIndex = translate_guest_qf(i_wire.dst_queue_family, svc);
        b.image = img->handle;
        b.subresourceRange = to_vk_subresource_range(i_wire.subresource_range);
        out.imgs.push_back(b);
    }
    out.dep = VkDependencyInfo{};
    out.dep.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
    out.dep.dependencyFlags = static_cast<VkDependencyFlags>(dep_flags);
    out.dep.memoryBarrierCount = static_cast<uint32_t>(out.mems.size());
    out.dep.pMemoryBarriers = out.mems.empty() ? nullptr : out.mems.data();
    out.dep.bufferMemoryBarrierCount = static_cast<uint32_t>(out.bufs.size());
    out.dep.pBufferMemoryBarriers = out.bufs.empty() ? nullptr : out.bufs.data();
    out.dep.imageMemoryBarrierCount = static_cast<uint32_t>(out.imgs.size());
    out.dep.pImageMemoryBarriers = out.imgs.empty() ? nullptr : out.imgs.data();
    return VK_SUCCESS;
}

[[nodiscard]] std::vector<uint8_t> serialize_dep_v2_canonical(const DependencyV2Storage& dep) {
    VkWireWriter w;
    (void)w.write_pod<uint32_t>(static_cast<uint32_t>(dep.dep.dependencyFlags));
    (void)w.write_pod<uint32_t>(static_cast<uint32_t>(dep.mems.size()));
    for (const auto& m : dep.mems) {
        (void)w.write_pod<uint64_t>(static_cast<uint64_t>(m.srcStageMask));
        (void)w.write_pod<uint64_t>(static_cast<uint64_t>(m.srcAccessMask));
        (void)w.write_pod<uint64_t>(static_cast<uint64_t>(m.dstStageMask));
        (void)w.write_pod<uint64_t>(static_cast<uint64_t>(m.dstAccessMask));
    }
    (void)w.write_pod<uint32_t>(static_cast<uint32_t>(dep.bufs.size()));
    for (const auto& b : dep.bufs) {
        (void)w.write_pod<uint64_t>(static_cast<uint64_t>(b.srcStageMask));
        (void)w.write_pod<uint64_t>(static_cast<uint64_t>(b.srcAccessMask));
        (void)w.write_pod<uint64_t>(static_cast<uint64_t>(b.dstStageMask));
        (void)w.write_pod<uint64_t>(static_cast<uint64_t>(b.dstAccessMask));
        (void)w.write_pod<uint32_t>(b.srcQueueFamilyIndex);
        (void)w.write_pod<uint32_t>(b.dstQueueFamilyIndex);
        (void)w.write_pod<uint64_t>(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(b.buffer)));
        (void)w.write_pod<uint64_t>(static_cast<uint64_t>(b.offset));
        (void)w.write_pod<uint64_t>(static_cast<uint64_t>(b.size));
    }
    (void)w.write_pod<uint32_t>(static_cast<uint32_t>(dep.imgs.size()));
    for (const auto& im : dep.imgs) {
        (void)w.write_pod<uint64_t>(static_cast<uint64_t>(im.srcStageMask));
        (void)w.write_pod<uint64_t>(static_cast<uint64_t>(im.srcAccessMask));
        (void)w.write_pod<uint64_t>(static_cast<uint64_t>(im.dstStageMask));
        (void)w.write_pod<uint64_t>(static_cast<uint64_t>(im.dstAccessMask));
        (void)w.write_pod<uint32_t>(static_cast<uint32_t>(im.oldLayout));
        (void)w.write_pod<uint32_t>(static_cast<uint32_t>(im.newLayout));
        (void)w.write_pod<uint32_t>(im.srcQueueFamilyIndex);
        (void)w.write_pod<uint32_t>(im.dstQueueFamilyIndex);
        (void)w.write_pod<uint64_t>(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(im.image)));
        (void)w.write_pod<uint32_t>(static_cast<uint32_t>(im.subresourceRange.aspectMask));
        (void)w.write_pod<uint32_t>(im.subresourceRange.baseMipLevel);
        (void)w.write_pod<uint32_t>(im.subresourceRange.levelCount);
        (void)w.write_pod<uint32_t>(im.subresourceRange.baseArrayLayer);
        (void)w.write_pod<uint32_t>(im.subresourceRange.layerCount);
    }
    return w.finish_reply(VK_SUCCESS, 0ULL);
}

[[nodiscard]] bool dep_v2_has_host_stage(const DependencyV2Storage& dep) noexcept {
    for (const auto& m : dep.mems) {
        if (((m.srcStageMask | m.dstStageMask) & VK_PIPELINE_STAGE_2_HOST_BIT) != 0ULL) {
            return true;
        }
    }
    for (const auto& b : dep.bufs) {
        if (((b.srcStageMask | b.dstStageMask) & VK_PIPELINE_STAGE_2_HOST_BIT) != 0ULL) {
            return true;
        }
    }
    for (const auto& im : dep.imgs) {
        if (((im.srcStageMask | im.dstStageMask) & VK_PIPELINE_STAGE_2_HOST_BIT) != 0ULL) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] bool dep_v2_has_non_host_src_stage(const DependencyV2Storage& dep) noexcept {
    auto bad = [](VkPipelineStageFlags2 s) noexcept {
        return (s & ~static_cast<VkPipelineStageFlags2>(VK_PIPELINE_STAGE_2_HOST_BIT)) != 0ULL;
    };
    for (const auto& m : dep.mems) {
        if (bad(m.srcStageMask)) return true;
    }
    for (const auto& b : dep.bufs) {
        if (bad(b.srcStageMask)) return true;
    }
    for (const auto& im : dep.imgs) {
        if (bad(im.srcStageMask)) return true;
    }
    return false;
}

[[nodiscard]] bool validate_event_wait_against_state(
    const VulkanResourceTable::EventSignalState& cur,
    const VulkanResourceTable::RecordedEventOp& op,
    bool require_signaled = false) noexcept {
    using Kind = VulkanResourceTable::EventSignalKind;
    using Op = VulkanResourceTable::RecordedEventOp::Op;
    if (op.op == Op::WaitV1) {
        if (cur.kind == Kind::CmdSetV2) {
            return false;
        }
        if (cur.kind == Kind::Reset) {
            return !require_signaled;
        }
        if (cur.kind == Kind::CmdSetV1 &&
            (op.stage_mask & cur.v1_stage_mask) != cur.v1_stage_mask) {
            return false;
        }
        if (cur.kind == Kind::HostSet &&
            (op.stage_mask & VK_PIPELINE_STAGE_HOST_BIT) == 0u) {
            return false;
        }
        return true;
    }
    if (op.op == Op::WaitV2) {
        if (cur.kind == Kind::CmdSetV1) {
            return false;
        }
        if (cur.kind == Kind::Reset) {
            return !require_signaled;
        }
        if (cur.kind == Kind::CmdSetV2 && cur.v2_dep_canonical != op.dep_v2_canonical) {
            return false;
        }
        if (cur.kind == Kind::HostSet && op.v2_has_non_host_src) {
            return false;
        }
        return true;
    }
    return true;
}

#ifdef _WIN32
[[nodiscard]] VkResult create_transient_staging_buffer(
    const VulkanHostServices& svc,
    const std::shared_ptr<VulkanLiveCounters>& counters,
    const std::vector<uint8_t>& bytes,
    TransientStagingBatch& batch,
    VkBuffer& out_buf) {
    out_buf = VK_NULL_HANDLE;
    if (bytes.empty()) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    VulkanHandleReservation allocation(counters, 2u);
    if (!allocation) {
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }

    VkBufferCreateInfo bci{};
    bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bci.size = bytes.size();
    bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

    TransientBufferAlloc alloc{};
    VkResult res = svc.vk->vkCreateBuffer(svc.device, &bci, nullptr, &alloc.buffer);
    if (res != VK_SUCCESS || alloc.buffer == VK_NULL_HANDLE) {
        return (res != VK_SUCCESS) ? res : VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    allocation.commit();

    auto fail_cleanup = [&]() {
        if (alloc.memory != VK_NULL_HANDLE) {
            svc.vk->vkFreeMemory(svc.device, alloc.memory, nullptr);
            counters->track(-1);
        }
        if (alloc.buffer != VK_NULL_HANDLE) {
            svc.vk->vkDestroyBuffer(svc.device, alloc.buffer, nullptr);
            counters->track(-1);
        }
    };

    VkMemoryRequirements reqs{};
    svc.vk->vkGetBufferMemoryRequirements(svc.device, alloc.buffer, &reqs);
    uint32_t mem_type = UINT32_MAX;
    bool coherent = false;
    if (!resolve_host_coherent_mem_type(svc, reqs.memoryTypeBits, mem_type, coherent)) {
        fail_cleanup();
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }

    VkMemoryAllocateInfo mai{};
    mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    mai.allocationSize = reqs.size;
    mai.memoryTypeIndex = mem_type;
    res = svc.vk->vkAllocateMemory(svc.device, &mai, nullptr, &alloc.memory);
    if (res != VK_SUCCESS || alloc.memory == VK_NULL_HANDLE) {
        fail_cleanup();
        return (res != VK_SUCCESS) ? res : VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    allocation.commit();

    res = svc.vk->vkBindBufferMemory(svc.device, alloc.buffer, alloc.memory, 0ULL);
    if (res != VK_SUCCESS) {
        fail_cleanup();
        return res;
    }

    void* mapped = nullptr;
    res = svc.vk->vkMapMemory(svc.device, alloc.memory, 0ULL, VK_WHOLE_SIZE, 0u, &mapped);
    if (res != VK_SUCCESS || mapped == nullptr) {
        fail_cleanup();
        return (res != VK_SUCCESS) ? res : VK_ERROR_MEMORY_MAP_FAILED;
    }
    std::memcpy(mapped, bytes.data(), bytes.size());
    if (!coherent && svc.vk->vkFlushMappedMemoryRanges != nullptr) {
        VkMappedMemoryRange flush_range{};
        flush_range.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
        flush_range.memory = alloc.memory;
        flush_range.offset = 0ULL;
        flush_range.size = VK_WHOLE_SIZE;
        (void)svc.vk->vkFlushMappedMemoryRanges(svc.device, 1u, &flush_range);
    }
    svc.vk->vkUnmapMemory(svc.device, alloc.memory);

    out_buf = alloc.buffer;
    batch.allocs.push_back(alloc);
    return VK_SUCCESS;
}

[[nodiscard]] VkResult build_transcoded_copy_regions(
    VulkanResourceTable& table,
    const VulkanResourceTable::BufferEntry& src_buf,
    const VulkanResourceTable::ImageEntry& dst_img,
    const TranscodedImageInfo& tinfo,
    const std::vector<vk_wire::WireBufferImageCopy>& wire_regions,
    std::vector<uint8_t>& out_combined_bc,
    std::vector<vk_wire::WireBufferImageCopy>& out_rewritten_regions) {
    const auto& svc = table.services();
    if (svc.transcoder == nullptr || svc.compute_context == nullptr) {
        return VK_ERROR_FORMAT_NOT_SUPPORTED;
    }
    if (src_buf.bound_memory_id == 0ULL) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    const auto* src_mem = table.find_memory(src_buf.bound_memory_id);
    if (!VulkanResourceTable::is_memory_usable(src_mem) || src_mem->mapped_ptr == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (!src_mem->host_coherent && svc.vk->vkInvalidateMappedMemoryRanges != nullptr) {
        VkMappedMemoryRange range{};
        range.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
        range.memory = src_mem->handle;
        range.offset = 0ULL;
        range.size = VK_WHOLE_SIZE;
        (void)svc.vk->vkInvalidateMappedMemoryRanges(svc.device, 1u, &range);
    }

    const auto* mem_base = static_cast<const uint8_t*>(src_mem->mapped_ptr);
    out_combined_bc.clear();
    out_rewritten_regions.clear();
    out_rewritten_regions.reserve(wire_regions.size());

    std::vector<uint8_t> tight_src_scratch;

    for (const auto& reg : wire_regions) {
        if (reg.image_subresource.mip_level >= dst_img.mip_levels ||
            reg.image_subresource.layer_count == 0u ||
            reg.image_subresource.base_array_layer > dst_img.array_layers ||
            reg.image_subresource.layer_count > dst_img.array_layers - reg.image_subresource.base_array_layer ||
            reg.image_offset.x < 0 || reg.image_offset.y < 0 || reg.image_offset.z != 0 ||
            reg.image_extent.width == 0u || reg.image_extent.height == 0u || reg.image_extent.depth != 1u ||
            (reg.image_offset.x % 4) != 0 || (reg.image_offset.y % 4) != 0) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        const uint32_t mip_w = std::max(1u, dst_img.width >> reg.image_subresource.mip_level);
        const uint32_t mip_h = std::max(1u, dst_img.height >> reg.image_subresource.mip_level);
        const auto ox = static_cast<uint32_t>(reg.image_offset.x);
        const auto oy = static_cast<uint32_t>(reg.image_offset.y);
        if (ox > mip_w || reg.image_extent.width > mip_w - ox ||
            oy > mip_h || reg.image_extent.height > mip_h - oy) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        if (reg.buffer_row_length != 0u && reg.buffer_row_length < reg.image_extent.width) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        if (reg.buffer_image_height != 0u && reg.buffer_image_height < reg.image_extent.height) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }

        // Probe format block geometry + tight BC size via validate_compressed_vk_upload.
        auto plan_res = validate_compressed_vk_upload(
            tinfo.guest_vk_format,
            reg.image_extent.width,
            reg.image_extent.height,
            TextureTranscoder::kMaxCompressedPayloadBytes);
        if (!plan_res.has_value()) {
            return VK_ERROR_FORMAT_NOT_SUPPORTED;
        }
        const CompressedTexPlan& plan = *plan_res;

        const uint32_t row_texels = (reg.buffer_row_length != 0u) ? reg.buffer_row_length : reg.image_extent.width;
        const uint32_t img_texels = (reg.buffer_image_height != 0u) ? reg.buffer_image_height : reg.image_extent.height;
        const uint64_t row_blocks =
            (static_cast<uint64_t>(row_texels) + plan.src_block_w - 1ULL) / plan.src_block_w;
        const uint64_t img_blocks_h =
            (static_cast<uint64_t>(img_texels) + plan.src_block_h - 1ULL) / plan.src_block_h;

        uint64_t src_row_stride = 0ULL;
        uint64_t src_slice_stride = 0ULL;
        uint64_t tight_row_bytes = 0ULL;
        if (!checked_mul_u64(row_blocks, plan.src_block_bytes, src_row_stride) ||
            !checked_mul_u64(img_blocks_h, src_row_stride, src_slice_stride) ||
            !checked_mul_u64(plan.src_blocks_x, plan.src_block_bytes, tight_row_bytes)) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }

        // Align the BC block staging offset to 16 bytes for every rewritten region.
        const size_t bc_region_offset = (out_combined_bc.size() + 15u) & ~size_t{15u};
        out_combined_bc.resize(bc_region_offset, 0u);

        for (uint32_t layer = 0u; layer < reg.image_subresource.layer_count; ++layer) {
            uint64_t layer_rel_off = 0ULL;
            if (!checked_mul_u64(layer, src_slice_stride, layer_rel_off) ||
                reg.buffer_offset > std::numeric_limits<uint64_t>::max() - layer_rel_off) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            const uint64_t buf_off = reg.buffer_offset + layer_rel_off;

            uint64_t last_row_off = 0ULL;
            if (!checked_mul_u64(static_cast<uint64_t>(plan.src_blocks_y - 1u), src_row_stride, last_row_off) ||
                last_row_off > std::numeric_limits<uint64_t>::max() - tight_row_bytes) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            const uint64_t layer_span = last_row_off + tight_row_bytes;
            if (buf_off > src_buf.size || layer_span > src_buf.size - buf_off ||
                src_buf.bound_memory_offset > src_mem->allocation_size ||
                buf_off > src_mem->allocation_size - src_buf.bound_memory_offset ||
                layer_span > src_mem->allocation_size - src_buf.bound_memory_offset - buf_off) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }

            const uint8_t* layer_src_ptr = mem_base + src_buf.bound_memory_offset + buf_off;
            const void* transcode_input = layer_src_ptr;
            if (src_row_stride != tight_row_bytes) {
                tight_src_scratch.resize(static_cast<size_t>(plan.expected_src_bytes));
                for (uint32_t r = 0u; r < plan.src_blocks_y; ++r) {
                    std::memcpy(
                        tight_src_scratch.data() + static_cast<size_t>(r) * tight_row_bytes,
                        layer_src_ptr + static_cast<size_t>(r) * src_row_stride,
                        static_cast<size_t>(tight_row_bytes));
                }
                transcode_input = tight_src_scratch.data();
            }

            auto validated_slice = validate_compressed_vk_upload(
                tinfo.guest_vk_format,
                reg.image_extent.width,
                reg.image_extent.height,
                plan.expected_src_bytes);
            if (!validated_slice.has_value()) {
                return VK_ERROR_FORMAT_NOT_SUPPORTED;
            }

            std::expected<std::vector<uint8_t>, std::string> bc_res;
            if (svc.transcoder_mutex != nullptr) {
                std::lock_guard tc_lock(*svc.transcoder_mutex);
                bc_res = svc.transcoder->transcode_to_bc_bytes(
                    svc.compute_context,
                    *validated_slice,
                    transcode_input,
                    static_cast<size_t>(plan.expected_src_bytes));
            } else {
                bc_res = svc.transcoder->transcode_to_bc_bytes(
                    svc.compute_context,
                    *validated_slice,
                    transcode_input,
                    static_cast<size_t>(plan.expected_src_bytes));
            }
            if (!bc_res.has_value()) {
                return VK_ERROR_FORMAT_NOT_SUPPORTED;
            }
            out_combined_bc.insert(out_combined_bc.end(), bc_res->begin(), bc_res->end());
        }

        vk_wire::WireBufferImageCopy rw_reg = reg;
        rw_reg.buffer_offset = static_cast<uint64_t>(bc_region_offset);
        rw_reg.buffer_row_length = 0u;
        rw_reg.buffer_image_height = 0u;
        rw_reg.image_subresource.aspect_mask = static_cast<uint32_t>(VK_IMAGE_ASPECT_COLOR_BIT);
        out_rewritten_regions.push_back(rw_reg);
    }

    return VK_SUCCESS;
}
#endif // _WIN32

[[nodiscard]] VkResult emit_copy_buffer_to_image(
    const QivVkDispatchTable* vk,
    VkCommandBuffer cmd_buf,
    VkBuffer src_buf,
    VkImage dst_img,
    uint32_t dst_layout,
    const std::vector<vk_wire::WireBufferImageCopy>& wire_regions,
    bool use_v2) {
    if (use_v2) {
        auto copy2 = pick_fn(vk->vkCmdCopyBufferToImage2, vk->vkCmdCopyBufferToImage2KHR);
        if (copy2 == nullptr) {
            return VK_ERROR_EXTENSION_NOT_PRESENT;
        }
        std::vector<VkBufferImageCopy2> regs;
        regs.reserve(wire_regions.size());
        for (const auto& wr : wire_regions) {
            VkBufferImageCopy2 r{};
            r.sType = VK_STRUCTURE_TYPE_BUFFER_IMAGE_COPY_2;
            r.bufferOffset = wr.buffer_offset;
            r.bufferRowLength = wr.buffer_row_length;
            r.bufferImageHeight = wr.buffer_image_height;
            r.imageSubresource = to_vk_subresource_layers(wr.image_subresource);
            r.imageOffset = to_vk_offset3d(wr.image_offset);
            r.imageExtent = to_vk_extent3d(wr.image_extent);
            regs.push_back(r);
        }
        VkCopyBufferToImageInfo2 info{};
        info.sType = VK_STRUCTURE_TYPE_COPY_BUFFER_TO_IMAGE_INFO_2;
        info.srcBuffer = src_buf;
        info.dstImage = dst_img;
        info.dstImageLayout = static_cast<VkImageLayout>(dst_layout);
        info.regionCount = static_cast<uint32_t>(regs.size());
        info.pRegions = regs.data();
        copy2(cmd_buf, &info);
        return VK_SUCCESS;
    }

    std::vector<VkBufferImageCopy> regs;
    regs.reserve(wire_regions.size());
    for (const auto& wr : wire_regions) {
        VkBufferImageCopy r{};
        r.bufferOffset = wr.buffer_offset;
        r.bufferRowLength = wr.buffer_row_length;
        r.bufferImageHeight = wr.buffer_image_height;
        r.imageSubresource = to_vk_subresource_layers(wr.image_subresource);
        r.imageOffset = to_vk_offset3d(wr.image_offset);
        r.imageExtent = to_vk_extent3d(wr.image_extent);
        regs.push_back(r);
    }
    vk->vkCmdCopyBufferToImage(
        cmd_buf,
        src_buf,
        dst_img,
        static_cast<VkImageLayout>(dst_layout),
        static_cast<uint32_t>(regs.size()),
        regs.data());
    return VK_SUCCESS;
}

[[nodiscard]] bool push_constants_valid(
    std::span<const VulkanResourceTable::PushRange> ranges,
    uint32_t stage_flags,
    uint32_t offset,
    uint32_t size) noexcept {
    if (stage_flags == 0u || size == 0u || (offset % 4u) != 0u || (size % 4u) != 0u) {
        return false;
    }
    const uint64_t end = uint64_t{offset} + uint64_t{size};
    for (uint64_t word = offset; word < end; word += 4ULL) {
        uint32_t covering = 0u;
        for (const auto& r : ranges) {
            if (word >= r.offset && word + 4ULL <= uint64_t{r.offset} + uint64_t{r.size}) {
                covering |= r.stage_flags;
            }
        }
        if (covering != stage_flags) {
            return false;
        }
    }
    return true;
}

struct CmdRecordState {
    struct BoundDescriptorSet {
        uint64_t set_id = 0ULL;
        std::shared_ptr<const VulkanResourceTable::PipelineLayoutDef> bound_layout;
    };

    bool in_render_pass = false;
    bool in_dynamic_rendering = false;
    bool rendering_suspended = false;
    bool subpass_uses_secondaries = false;
    bool active_render_area_known = false;
    bool active_color_attachment_count_known = false;
    VkRect2D active_render_area{};
    uint32_t active_rp_layers = 1u;
    uint32_t active_rp_subpass_index = 0u;
    uint32_t active_rp_subpass_count = 0u;
    uint64_t active_rp_id = 0ULL;
    uint64_t active_fb_id = 0ULL;
    std::shared_ptr<const VulkanResourceTable::RenderPassCompatSig> active_rp_compat_sig;
    uint32_t active_color_attachment_count = 0u;
    uint32_t active_rp_subpass_samples = 0u;
    uint32_t active_dyn_flags = 0u;
    uint32_t active_dyn_view_mask = 0u;
    std::vector<uint32_t> active_dyn_color_formats;
    uint32_t active_dyn_depth_format = 0u;
    uint32_t active_dyn_stencil_format = 0u;
    uint32_t active_dyn_samples = 0u;
    VulkanResourceTable::DynamicRenderingSignature active_dyn_sig;
    VulkanResourceTable::DynamicRenderingSignature suspended_rendering_sig;
    uint64_t gfx_pipeline = 0ULL;
    bool gfx_uses_dynamic_rendering = false;
    uint32_t gfx_render_pass_subpass = 0u;
    std::shared_ptr<const VulkanResourceTable::RenderPassCompatSig> gfx_render_pass_compat_sig;
    uint32_t gfx_rasterization_samples = 1u;
    uint32_t gfx_dyn_view_mask = 0u;
    std::vector<uint32_t> gfx_dyn_color_formats;
    uint32_t gfx_dyn_depth_format = 0u;
    uint32_t gfx_dyn_stencil_format = 0u;
    uint32_t gfx_primitive_topology = 0u;
    bool gfx_primitive_restart_enable = false;
    bool gfx_dyn_primitive_topology = false;
    bool gfx_dyn_primitive_restart = false;
    uint32_t gfx_dynamic_state_mask = 0u;
    uint32_t gfx_static_viewport_count = 0u;
    uint32_t gfx_static_scissor_count = 0u;
    uint32_t gfx_static_polygon_mode = 0u;
    uint32_t gfx_static_cull_mode = 0u;
    bool gfx_static_rasterizer_discard = false;
    bool gfx_static_depth_bias_enable = false;
    bool gfx_static_depth_test_enable = false;
    bool gfx_static_depth_bounds_test_enable = false;
    bool gfx_static_stencil_test_enable = false;
    bool gfx_uses_blend_constants = false;
    bool gfx_has_geom_or_tess = false;
    bool gfx_can_emit_point_size = true;
    uint32_t dyn_state_set_mask = 0u;
    uint32_t dyn_state_set_since_bind_mask = 0u;
    uint32_t dyn_viewport_mask = 0u;
    uint32_t dyn_scissor_mask = 0u;
    uint32_t dyn_vp_count = 0u;
    uint32_t dyn_sc_count = 0u;
    uint32_t dyn_stencil_compare_faces = 0u;
    uint32_t dyn_stencil_write_faces = 0u;
    uint32_t dyn_stencil_ref_faces = 0u;
    uint32_t dyn_stencil_op_faces = 0u;
    uint32_t dyn_cull_mode = 0u;
    bool dyn_rasterizer_discard = false;
    bool dyn_depth_bias_enable = false;
    bool dyn_depth_test_enable = false;
    bool dyn_depth_bounds_test_enable = false;
    bool dyn_stencil_test_enable = false;
    bool dyn_topo_set = false;
    uint32_t dyn_topo = 0u;
    bool dyn_restart_set = false;
    bool dyn_restart = false;
    uint64_t compute_pipeline = 0ULL;
    bool compute_dispatch_base_allowed = false;
    uint32_t max_vertex_input_bindings = 32u;
    VulkanResourceTable::VertexBindingMask vertex_bindings_bound;
    VulkanResourceTable::VertexBindingMask vertex_bindings_needed;
    VulkanResourceTable::VertexBindingMask dyn_vertex_stride_set;
    std::unordered_map<uint32_t, uint64_t> dyn_vertex_strides;
    std::unordered_map<uint32_t, uint64_t> gfx_vertex_binding_min_stride;
    VulkanResourceTable* table_ptr = nullptr;
    CbImageLayoutTracker* cb_layouts_ptr = nullptr;
    std::vector<uint64_t> active_rp_att_view_ids;
    std::shared_ptr<const VulkanResourceTable::PipelineLayoutDef> gfx_pipeline_layout;
    std::vector<uint32_t> gfx_used_sets;
    std::vector<SpirvDescriptorBindingUse> gfx_used_bindings;
    std::shared_ptr<const VulkanResourceTable::PipelineLayoutDef> compute_pipeline_layout;
    std::vector<uint32_t> compute_used_sets;
    std::vector<SpirvDescriptorBindingUse> compute_used_bindings;
    std::unordered_map<uint32_t, BoundDescriptorSet> gfx_bound_sets;
    std::unordered_map<uint32_t, BoundDescriptorSet> compute_bound_sets;
    uint64_t index_buffer = 0ULL;
    uint64_t index_bytes_available = 0ULL;
    uint32_t index_stride = 0u;

    void note_dyn_state(VulkanResourceTable::DynStateBit bit) noexcept {
        const uint32_t mask = static_cast<uint32_t>(bit);
        dyn_state_set_mask |= mask;
        dyn_state_set_since_bind_mask |= mask;
    }

    [[nodiscard]] bool gfx_has_dyn(VulkanResourceTable::DynStateBit bit) const noexcept {
        return (gfx_dynamic_state_mask & static_cast<uint32_t>(bit)) != 0u;
    }

    [[nodiscard]] bool dyn_is_set(VulkanResourceTable::DynStateBit bit) const noexcept {
        return (dyn_state_set_mask & static_cast<uint32_t>(bit)) != 0u;
    }

    void init(
        VulkanResourceTable* tbl,
        CbImageLayoutTracker* layouts,
        uint32_t max_bindings,
        bool inherited_rp,
        bool inherited_dynamic_rendering) {
        table_ptr = tbl;
        cb_layouts_ptr = layouts;
        active_rp_att_view_ids.clear();
        in_render_pass = inherited_rp;
        in_dynamic_rendering = inherited_rp && inherited_dynamic_rendering;
        rendering_suspended = false;
        subpass_uses_secondaries = false;
        active_render_area_known = false;
        active_color_attachment_count_known = false;
        active_render_area = VkRect2D{};
        active_rp_layers = 1u;
        active_rp_subpass_index = 0u;
        active_rp_subpass_count = 0u;
        active_rp_id = 0ULL;
        active_fb_id = 0ULL;
        active_rp_compat_sig.reset();
        active_color_attachment_count = 0u;
        active_rp_subpass_samples = 0u;
        active_dyn_flags = 0u;
        active_dyn_view_mask = 0u;
        active_dyn_color_formats.clear();
        active_dyn_depth_format = 0u;
        active_dyn_stencil_format = 0u;
        active_dyn_samples = 0u;
        active_dyn_sig = VulkanResourceTable::DynamicRenderingSignature{};
        suspended_rendering_sig = VulkanResourceTable::DynamicRenderingSignature{};
        gfx_pipeline = 0ULL;
        gfx_uses_dynamic_rendering = false;
        gfx_render_pass_subpass = 0u;
        gfx_render_pass_compat_sig.reset();
        gfx_rasterization_samples = 1u;
        gfx_dyn_view_mask = 0u;
        gfx_dyn_color_formats.clear();
        gfx_dyn_depth_format = 0u;
        gfx_dyn_stencil_format = 0u;
        gfx_primitive_topology = 0u;
        gfx_primitive_restart_enable = false;
        gfx_dyn_primitive_topology = false;
        gfx_dyn_primitive_restart = false;
        gfx_dynamic_state_mask = 0u;
        gfx_static_viewport_count = 0u;
        gfx_static_scissor_count = 0u;
        gfx_static_polygon_mode = 0u;
        gfx_static_cull_mode = 0u;
        gfx_static_rasterizer_discard = false;
        gfx_static_depth_bias_enable = false;
        gfx_static_depth_test_enable = false;
        gfx_static_depth_bounds_test_enable = false;
        gfx_static_stencil_test_enable = false;
        gfx_uses_blend_constants = false;
        gfx_has_geom_or_tess = false;
        gfx_can_emit_point_size = true;
        dyn_state_set_mask = 0u;
        dyn_state_set_since_bind_mask = 0u;
        dyn_viewport_mask = 0u;
        dyn_scissor_mask = 0u;
        dyn_vp_count = 0u;
        dyn_sc_count = 0u;
        dyn_stencil_compare_faces = 0u;
        dyn_stencil_write_faces = 0u;
        dyn_stencil_ref_faces = 0u;
        dyn_stencil_op_faces = 0u;
        dyn_cull_mode = 0u;
        dyn_rasterizer_discard = false;
        dyn_depth_bias_enable = false;
        dyn_depth_test_enable = false;
        dyn_depth_bounds_test_enable = false;
        dyn_stencil_test_enable = false;
        dyn_topo_set = false;
        dyn_topo = 0u;
        dyn_restart_set = false;
        dyn_restart = false;
        compute_pipeline = 0ULL;
        compute_dispatch_base_allowed = false;
        max_vertex_input_bindings = (max_bindings > 0u) ? max_bindings : 32u;
        vertex_bindings_bound.reset(max_vertex_input_bindings);
        vertex_bindings_needed.reset(max_vertex_input_bindings);
        dyn_vertex_stride_set.reset(max_vertex_input_bindings);
        dyn_vertex_strides.clear();
        gfx_vertex_binding_min_stride.clear();
        gfx_pipeline_layout.reset();
        gfx_used_sets.clear();
        gfx_used_bindings.clear();
        compute_pipeline_layout.reset();
        compute_used_sets.clear();
        compute_used_bindings.clear();
        gfx_bound_sets.clear();
        compute_bound_sets.clear();
        index_buffer = 0ULL;
        index_bytes_available = 0ULL;
        index_stride = 0u;
    }

    [[nodiscard]] static bool image_view_matches_spirv_dim(
        uint32_t view_type, uint8_t dim, uint8_t arrayed) noexcept {
        switch (dim) {
            case 0u: // SpvDim1D
                return arrayed == 0u
                           ? (view_type == static_cast<uint32_t>(VK_IMAGE_VIEW_TYPE_1D))
                           : (view_type == static_cast<uint32_t>(VK_IMAGE_VIEW_TYPE_1D_ARRAY));
            case 1u: // SpvDim2D
                return arrayed == 0u
                           ? (view_type == static_cast<uint32_t>(VK_IMAGE_VIEW_TYPE_2D))
                           : (view_type == static_cast<uint32_t>(VK_IMAGE_VIEW_TYPE_2D_ARRAY));
            case 2u: // SpvDim3D
                return arrayed == 0u && view_type == static_cast<uint32_t>(VK_IMAGE_VIEW_TYPE_3D);
            case 3u: // SpvDimCube
                return arrayed == 0u
                           ? (view_type == static_cast<uint32_t>(VK_IMAGE_VIEW_TYPE_CUBE))
                           : (view_type == static_cast<uint32_t>(VK_IMAGE_VIEW_TYPE_CUBE_ARRAY));
            case 5u: // SpvDimBuffer (uses VkBufferView)
                return true;
            case 6u: // SpvDimSubpassData
                return arrayed == 0u &&
                       (view_type == static_cast<uint32_t>(VK_IMAGE_VIEW_TYPE_2D) ||
                        view_type == static_cast<uint32_t>(VK_IMAGE_VIEW_TYPE_2D_ARRAY));
            default:
                return false;
        }
    }

    [[nodiscard]] bool bound_sets_compatible(
        const std::unordered_map<uint32_t, BoundDescriptorSet>& bound,
        const VulkanResourceTable::PipelineLayoutDef* pipe_layout,
        std::span<const uint32_t> used_sets,
        std::span<const SpirvDescriptorBindingUse> used_bindings) const {
        if (used_sets.empty() && used_bindings.empty()) {
            return true;
        }
        if (pipe_layout == nullptr) {
            return false;
        }
        for (uint32_t set_idx : used_sets) {
            const auto it = bound.find(set_idx);
            if (it == bound.end() || it->second.set_id == 0ULL || !it->second.bound_layout) {
                return false;
            }
            if (!it->second.bound_layout->compatible_for_set(*pipe_layout, set_idx)) {
                return false;
            }
        }
        if (table_ptr != nullptr && table_ptr->services().physical_device != VK_NULL_HANDLE) {
            struct PendingDescLayout {
                uint64_t img_id = 0ULL;
                const VulkanResourceTable::ImageEntry* img = nullptr;
                uint32_t aspect_mask = 0u;
                uint32_t base_mip = 0u;
                uint32_t level_count = 0u;
                uint32_t base_layer = 0u;
                uint32_t layer_count = 0u;
                uint32_t layout = 0u;
            };
            std::vector<PendingDescLayout> pending_layouts;
            auto check_slot_resources = [&](const VulkanResourceTable::DescriptorSlotResources& slot,
                                            const VulkanResourceTable::DescriptorBindingSpec& spec,
                                            uint32_t elem,
                                            const SpirvDescriptorBindingUse& ub) -> bool {
                const uint64_t eff_sampler_id =
                    (slot.sampler_id != 0ULL)
                        ? slot.sampler_id
                        : ((elem < spec.immutable_sampler_ids.size()) ? spec.immutable_sampler_ids[elem] : 0ULL);
                bool unnorm_sampler = false;
                if (eff_sampler_id != 0ULL) {
                    if (const auto* smp = table_ptr->find_sampler(eff_sampler_id);
                        smp != nullptr && smp->unnormalized_coordinates) {
                        unnorm_sampler = true;
                        if (ub.forbids_unnormalized_sampler) {
                            return false;
                        }
                    }
                }
                if (!ub.has_image_type || ub.image_dim == 5u) {
                    return true;
                }
                const auto* iv = table_ptr->find_image_view(slot.image_view_id);
                if (iv == nullptr ||
                    !image_view_matches_spirv_dim(iv->view_type, ub.image_dim, ub.image_arrayed)) {
                    return false;
                }
                if (unnorm_sampler &&
                    ((iv->view_type != static_cast<uint32_t>(VK_IMAGE_VIEW_TYPE_1D) &&
                      iv->view_type != static_cast<uint32_t>(VK_IMAGE_VIEW_TYPE_2D)) ||
                     iv->layer_count != 1u || iv->level_count != 1u)) {
                    return false;
                }
                if (const auto* img = table_ptr->find_image(iv->image_id)) {
                    const bool img_is_ms = (img->samples != static_cast<uint32_t>(VK_SAMPLE_COUNT_1_BIT));
                    if (img_is_ms != (ub.image_ms != 0u)) {
                        return false;
                    }
                    if (cb_layouts_ptr != nullptr) {
                        if (slot.image_layout == 0u ||
                            !cb_layouts_ptr->check_descriptor_layout(
                                iv->image_id, *img, iv->aspect_mask,
                                iv->base_mip, iv->level_count, iv->base_layer, iv->layer_count,
                                slot.image_layout)) {
                            return false;
                        }
                        pending_layouts.push_back(PendingDescLayout{
                            .img_id = iv->image_id,
                            .img = img,
                            .aspect_mask = iv->aspect_mask,
                            .base_mip = iv->base_mip,
                            .level_count = iv->level_count,
                            .base_layer = iv->base_layer,
                            .layer_count = iv->layer_count,
                            .layout = slot.image_layout,
                        });
                    }
                }
                return true;
            };
            for (const auto& ub : used_bindings) {
                const auto bit = bound.find(ub.set);
                if (bit == bound.end() || bit->second.set_id == 0ULL) {
                    return false;
                }
                const auto* dset = table_ptr->find_descriptor_set(bit->second.set_id);
                if (dset == nullptr || !dset->layout_def) {
                    return false;
                }
                const auto lit = dset->layout_def->bindings.find(ub.binding);
                if (lit == dset->layout_def->bindings.end()) {
                    return false;
                }
                const auto& spec = lit->second;
                if (spec.descriptor_type == VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK) {
                    continue;
                }
                if (spec.descriptor_type == VK_DESCRIPTOR_TYPE_SAMPLER && !spec.immutable_sampler_ids.empty()) {
                    if (ub.forbids_unnormalized_sampler) {
                        for (uint64_t sid : spec.immutable_sampler_ids) {
                            if (const auto* smp = table_ptr->find_sampler(sid);
                                smp != nullptr && smp->unnormalized_coordinates) {
                                return false;
                            }
                        }
                    }
                    continue;
                }
                if ((spec.binding_flags & VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT) != 0u) {
                    const uint64_t lo = VulkanResourceTable::descriptor_slot_key(ub.binding, 0u);
                    const uint64_t hi = VulkanResourceTable::descriptor_slot_key(ub.binding, spec.descriptor_count);
                    for (auto sit = dset->slots.lower_bound(lo);
                         sit != dset->slots.end() && sit->first < hi; ++sit) {
                        const uint32_t elem = static_cast<uint32_t>(sit->first & 0xFFFFFFFFu);
                        if (!check_slot_resources(sit->second, spec, elem, ub)) {
                            return false;
                        }
                    }
                    continue;
                }
                for (uint32_t elem = 0u; elem < spec.descriptor_count; ++elem) {
                    const auto sit = dset->slots.find(VulkanResourceTable::descriptor_slot_key(ub.binding, elem));
                    if (sit == dset->slots.end() || !check_slot_resources(sit->second, spec, elem, ub)) {
                        return false;
                    }
                }
            }
            if (cb_layouts_ptr != nullptr) {
                for (const auto& pl : pending_layouts) {
                    cb_layouts_ptr->record_descriptor_layout(
                        pl.img_id, *pl.img, pl.aspect_mask,
                        pl.base_mip, pl.level_count, pl.base_layer, pl.layer_count,
                        pl.layout);
                }
            }
        }
        return true;
    }

    [[nodiscard]] static uint32_t topology_class(uint32_t topo) noexcept {
        switch (static_cast<VkPrimitiveTopology>(topo)) {
            case VK_PRIMITIVE_TOPOLOGY_POINT_LIST:
                return 1u;
            case VK_PRIMITIVE_TOPOLOGY_LINE_LIST:
            case VK_PRIMITIVE_TOPOLOGY_LINE_STRIP:
            case VK_PRIMITIVE_TOPOLOGY_LINE_LIST_WITH_ADJACENCY:
            case VK_PRIMITIVE_TOPOLOGY_LINE_STRIP_WITH_ADJACENCY:
                return 2u;
            case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST:
            case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP:
            case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN:
            case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST_WITH_ADJACENCY:
            case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP_WITH_ADJACENCY:
                return 3u;
            case VK_PRIMITIVE_TOPOLOGY_PATCH_LIST:
                return 4u;
            default:
                return 0u;
        }
    }

    [[nodiscard]] static bool is_list_or_patch_topology(uint32_t topo) noexcept {
        switch (static_cast<VkPrimitiveTopology>(topo)) {
            case VK_PRIMITIVE_TOPOLOGY_POINT_LIST:
            case VK_PRIMITIVE_TOPOLOGY_LINE_LIST:
            case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST:
            case VK_PRIMITIVE_TOPOLOGY_LINE_LIST_WITH_ADJACENCY:
            case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST_WITH_ADJACENCY:
            case VK_PRIMITIVE_TOPOLOGY_PATCH_LIST:
                return true;
            default:
                return false;
        }
    }

    [[nodiscard]] bool can_draw() const {
        using D = VulkanResourceTable::DynStateBit;
        if (!in_render_pass || subpass_uses_secondaries || gfx_pipeline == 0ULL ||
            (dyn_state_set_since_bind_mask & ~gfx_dynamic_state_mask) != 0u ||
            !vertex_bindings_bound.contains_all(vertex_bindings_needed) ||
            !bound_sets_compatible(gfx_bound_sets, gfx_pipeline_layout.get(), gfx_used_sets, gfx_used_bindings)) {
            return false;
        }
        if (in_dynamic_rendering) {
            if (!gfx_uses_dynamic_rendering ||
                gfx_dyn_view_mask != active_dyn_view_mask ||
                (active_dyn_samples != 0u && gfx_rasterization_samples != active_dyn_samples) ||
                gfx_dyn_color_formats != active_dyn_color_formats ||
                gfx_dyn_depth_format != active_dyn_depth_format ||
                gfx_dyn_stencil_format != active_dyn_stencil_format) {
                return false;
            }
        } else {
            if (gfx_uses_dynamic_rendering ||
                gfx_render_pass_subpass != active_rp_subpass_index ||
                !gfx_render_pass_compat_sig || !active_rp_compat_sig ||
                !(*gfx_render_pass_compat_sig == *active_rp_compat_sig) ||
                (active_rp_subpass_samples != 0u && gfx_rasterization_samples != active_rp_subpass_samples)) {
                return false;
            }
        }
        if (gfx_dyn_primitive_topology &&
            (!dyn_topo_set || topology_class(dyn_topo) != topology_class(gfx_primitive_topology))) {
            return false;
        }
        if (gfx_dyn_primitive_restart && !dyn_restart_set) {
            return false;
        }
        const uint32_t eff_topo = gfx_dyn_primitive_topology ? dyn_topo : gfx_primitive_topology;
        const bool eff_restart = gfx_dyn_primitive_restart ? dyn_restart : gfx_primitive_restart_enable;
        if (eff_restart && is_list_or_patch_topology(eff_topo)) {
            return false;
        }
        if ((eff_topo == static_cast<uint32_t>(VK_PRIMITIVE_TOPOLOGY_POINT_LIST) ||
             gfx_static_polygon_mode == static_cast<uint32_t>(VK_POLYGON_MODE_POINT)) &&
            !gfx_can_emit_point_size) {
            return false;
        }
        if (gfx_has_dyn(D::VertexInputBindingStride)) {
            if (!dyn_vertex_stride_set.contains_all(vertex_bindings_needed)) {
                return false;
            }
            for (const auto& [binding, min_stride] : gfx_vertex_binding_min_stride) {
                const auto sit = dyn_vertex_strides.find(binding);
                if (sit == dyn_vertex_strides.end()) {
                    return false;
                }
                if (sit->second != 0ULL && sit->second < min_stride) {
                    return false;
                }
            }
        }
        if (gfx_has_dyn(D::RasterizerDiscardEnable) && !dyn_is_set(D::RasterizerDiscardEnable)) {
            return false;
        }
        const bool eff_discard = gfx_has_dyn(D::RasterizerDiscardEnable)
                                     ? dyn_rasterizer_discard
                                     : gfx_static_rasterizer_discard;
        if (!eff_discard) {
            if (gfx_has_dyn(D::Viewport)) {
                const uint32_t req_mask =
                    (gfx_static_viewport_count >= 32u) ? ~0u : ((1u << gfx_static_viewport_count) - 1u);
                if (!dyn_is_set(D::Viewport) || (dyn_viewport_mask & req_mask) != req_mask) {
                    return false;
                }
            }
            if (gfx_has_dyn(D::Scissor)) {
                const uint32_t req_mask =
                    (gfx_static_scissor_count >= 32u) ? ~0u : ((1u << gfx_static_scissor_count) - 1u);
                if (!dyn_is_set(D::Scissor) || (dyn_scissor_mask & req_mask) != req_mask) {
                    return false;
                }
            }
            if (gfx_has_dyn(D::ViewportWithCount) && (!dyn_is_set(D::ViewportWithCount) || dyn_vp_count == 0u)) {
                return false;
            }
            if (gfx_has_dyn(D::ScissorWithCount) && (!dyn_is_set(D::ScissorWithCount) || dyn_sc_count == 0u)) {
                return false;
            }
            if (gfx_has_dyn(D::ViewportWithCount) || gfx_has_dyn(D::ScissorWithCount)) {
                const uint32_t eff_vp_cnt =
                    gfx_has_dyn(D::ViewportWithCount) ? dyn_vp_count : gfx_static_viewport_count;
                const uint32_t eff_sc_cnt =
                    gfx_has_dyn(D::ScissorWithCount) ? dyn_sc_count : gfx_static_scissor_count;
                if (eff_vp_cnt == 0u || eff_vp_cnt != eff_sc_cnt) {
                    return false;
                }
            }
            if (gfx_has_dyn(D::LineWidth) && !dyn_is_set(D::LineWidth)) {
                const bool draws_lines =
                    (gfx_static_polygon_mode == static_cast<uint32_t>(VK_POLYGON_MODE_LINE)) ||
                    (topology_class(eff_topo) == 2u) || gfx_has_geom_or_tess;
                if (draws_lines) {
                    return false;
                }
            }
            if (gfx_has_dyn(D::BlendConstants) && gfx_uses_blend_constants && !dyn_is_set(D::BlendConstants)) {
                return false;
            }
            if (gfx_has_dyn(D::CullMode) && !dyn_is_set(D::CullMode)) {
                return false;
            }
            if (gfx_has_dyn(D::FrontFace) && !dyn_is_set(D::FrontFace)) {
                return false;
            }
            if (gfx_has_dyn(D::DepthBiasEnable) && !dyn_is_set(D::DepthBiasEnable)) {
                return false;
            }
            const bool eff_depth_bias = gfx_has_dyn(D::DepthBiasEnable)
                                            ? dyn_depth_bias_enable
                                            : gfx_static_depth_bias_enable;
            if (eff_depth_bias && gfx_has_dyn(D::DepthBias) && !dyn_is_set(D::DepthBias)) {
                return false;
            }
            if (gfx_has_dyn(D::DepthTestEnable) && !dyn_is_set(D::DepthTestEnable)) {
                return false;
            }
            const bool eff_depth_test = gfx_has_dyn(D::DepthTestEnable)
                                            ? dyn_depth_test_enable
                                            : gfx_static_depth_test_enable;
            if (eff_depth_test) {
                if (gfx_has_dyn(D::DepthWriteEnable) && !dyn_is_set(D::DepthWriteEnable)) {
                    return false;
                }
                if (gfx_has_dyn(D::DepthCompareOp) && !dyn_is_set(D::DepthCompareOp)) {
                    return false;
                }
            }
            if (gfx_has_dyn(D::DepthBoundsTestEnable) && !dyn_is_set(D::DepthBoundsTestEnable)) {
                return false;
            }
            const bool eff_depth_bounds = gfx_has_dyn(D::DepthBoundsTestEnable)
                                              ? dyn_depth_bounds_test_enable
                                              : gfx_static_depth_bounds_test_enable;
            if (eff_depth_bounds && gfx_has_dyn(D::DepthBounds) && !dyn_is_set(D::DepthBounds)) {
                return false;
            }
            if (gfx_has_dyn(D::StencilTestEnable) && !dyn_is_set(D::StencilTestEnable)) {
                return false;
            }
            const bool eff_stencil_test = gfx_has_dyn(D::StencilTestEnable)
                                              ? dyn_stencil_test_enable
                                              : gfx_static_stencil_test_enable;
            if (eff_stencil_test) {
                const uint32_t eff_cull = gfx_has_dyn(D::CullMode) ? dyn_cull_mode : gfx_static_cull_mode;
                uint32_t req_faces = 0u;
                if ((eff_cull & VK_CULL_MODE_FRONT_BIT) == 0u) {
                    req_faces |= VK_STENCIL_FACE_FRONT_BIT;
                }
                if ((eff_cull & VK_CULL_MODE_BACK_BIT) == 0u) {
                    req_faces |= VK_STENCIL_FACE_BACK_BIT;
                }
                auto stencil_faces_ok = [&](D bit, uint32_t set_faces) noexcept {
                    return !gfx_has_dyn(bit) ||
                           (dyn_is_set(bit) && set_faces != 0u && (set_faces & req_faces) == req_faces);
                };
                if (!stencil_faces_ok(D::StencilCompareMask, dyn_stencil_compare_faces) ||
                    !stencil_faces_ok(D::StencilWriteMask, dyn_stencil_write_faces) ||
                    !stencil_faces_ok(D::StencilReference, dyn_stencil_ref_faces) ||
                    !stencil_faces_ok(D::StencilOp, dyn_stencil_op_faces)) {
                    return false;
                }
            }
        }
        return true;
    }

    [[nodiscard]] bool can_draw_indexed(uint32_t first_index, uint32_t index_count) const {
        if (!can_draw() || index_buffer == 0ULL || index_stride == 0u) {
            return false;
        }
        const uint64_t needed_indices = uint64_t{first_index} + uint64_t{index_count};
        const uint64_t available_indices = index_bytes_available / uint64_t{index_stride};
        return needed_indices <= available_indices;
    }

    [[nodiscard]] bool can_draw_indexed_indirect() const {
        return can_draw() && index_buffer != 0ULL && index_stride != 0u;
    }

    [[nodiscard]] bool can_dispatch() const {
        return !in_render_pass && compute_pipeline != 0ULL &&
               bound_sets_compatible(
                   compute_bound_sets, compute_pipeline_layout.get(), compute_used_sets, compute_used_bindings);
    }

    void after_execute_commands() noexcept {
        gfx_pipeline = 0ULL;
        gfx_uses_dynamic_rendering = false;
        gfx_render_pass_subpass = 0u;
        gfx_render_pass_compat_sig.reset();
        gfx_rasterization_samples = 1u;
        gfx_dyn_view_mask = 0u;
        gfx_dyn_color_formats.clear();
        gfx_dyn_depth_format = 0u;
        gfx_dyn_stencil_format = 0u;
        gfx_primitive_topology = 0u;
        gfx_primitive_restart_enable = false;
        gfx_dyn_primitive_topology = false;
        gfx_dyn_primitive_restart = false;
        gfx_dynamic_state_mask = 0u;
        gfx_static_viewport_count = 0u;
        gfx_static_scissor_count = 0u;
        gfx_static_polygon_mode = 0u;
        gfx_static_cull_mode = 0u;
        gfx_static_rasterizer_discard = false;
        gfx_static_depth_bias_enable = false;
        gfx_static_depth_test_enable = false;
        gfx_static_depth_bounds_test_enable = false;
        gfx_static_stencil_test_enable = false;
        gfx_uses_blend_constants = false;
        gfx_has_geom_or_tess = false;
        gfx_can_emit_point_size = true;
        dyn_state_set_mask = 0u;
        dyn_state_set_since_bind_mask = 0u;
        dyn_viewport_mask = 0u;
        dyn_scissor_mask = 0u;
        dyn_vp_count = 0u;
        dyn_sc_count = 0u;
        dyn_stencil_compare_faces = 0u;
        dyn_stencil_write_faces = 0u;
        dyn_stencil_ref_faces = 0u;
        dyn_stencil_op_faces = 0u;
        dyn_cull_mode = 0u;
        dyn_rasterizer_discard = false;
        dyn_depth_bias_enable = false;
        dyn_depth_test_enable = false;
        dyn_depth_bounds_test_enable = false;
        dyn_stencil_test_enable = false;
        dyn_topo_set = false;
        dyn_topo = 0u;
        dyn_restart_set = false;
        dyn_restart = false;
        compute_pipeline = 0ULL;
        compute_dispatch_base_allowed = false;
        vertex_bindings_bound.clear();
        vertex_bindings_needed.clear();
        dyn_vertex_stride_set.clear();
        dyn_vertex_strides.clear();
        gfx_vertex_binding_min_stride.clear();
        gfx_pipeline_layout.reset();
        gfx_used_sets.clear();
        gfx_used_bindings.clear();
        compute_pipeline_layout.reset();
        compute_used_sets.clear();
        compute_used_bindings.clear();
        gfx_bound_sets.clear();
        compute_bound_sets.clear();
        index_buffer = 0ULL;
        index_bytes_available = 0ULL;
        index_stride = 0u;
    }
};

struct CmdReplayState {
    VulkanResourceTable& table;
    uint64_t cmd_buf_id = 0ULL;
    uint32_t cmd_level = 0u;
    VkCommandBuffer cmd_buf = VK_NULL_HANDLE;
    std::shared_ptr<TransientStagingBatch> staging;
    std::unordered_set<uint64_t> touched_sc_set;
    std::unordered_map<uint64_t, uint32_t> sc_exit_layouts;
    CbImageLayoutTracker cb_layouts;
    std::vector<VulkanResourceTable::SecondaryCbRef> executed_secondary_cbs;
    std::unordered_set<uint64_t> exclusive_secondary_ids;
    struct ActiveQuery {
        uint64_t qp_id = 0ULL;
        VkQueryPool handle = VK_NULL_HANDLE;
        uint32_t query = 0u;
        uint32_t query_type = 0u;
        bool in_render_pass = false;
    };

    std::unordered_map<uint64_t, VulkanResourceTable::EventSignalState> cb_event_state;
    std::vector<VulkanResourceTable::RecordedEventOp> event_ops;
    std::vector<ActiveQuery> active_queries;
    std::vector<VulkanResourceTable::RecordedQueryOp> query_ops;
    std::vector<VulkanResourceTable::RecordedIndirectOp> indirect_ops;
    uint64_t total_draw_vertices = 0ULL;
    uint64_t total_dispatch_workgroups = 0ULL;
    RecordedResources resources;
    VulkanResourceTable::RecordedClearBounds recorded_clears;
    uint32_t cmd_index = 0u;
    bool starts_resuming_rendering = false;
    VulkanResourceTable::DynamicRenderingSignature start_resume_sig;
    CmdRecordState record_state;

    template <typename Entry>
    const Entry* record(uint64_t id, RecordedResourceType type, const Entry* entry) {
        if (entry != nullptr && entry->handle != VK_NULL_HANDLE) {
            resources.try_emplace(id, RecordedResource{type});
        }
        return entry;
    }

    void mark_swapchain_image(uint64_t img_id, uint32_t sanitized_layout) {
        if (const auto* img = table.find_image(img_id); img != nullptr && img->is_swapchain_image) {
            touched_sc_set.insert(img_id);
            sc_exit_layouts[img_id] = sanitized_layout;
        }
    }
};

[[nodiscard]] bool is_valid_stencil_face_mask(uint32_t mask) noexcept {
    return mask != 0u && (mask & ~static_cast<uint32_t>(VK_STENCIL_FACE_FRONT_AND_BACK)) == 0u;
}

[[nodiscard]] bool is_valid_primitive_topology(uint32_t topo, uint64_t feature_bits) noexcept {
    if (topo > static_cast<uint32_t>(VK_PRIMITIVE_TOPOLOGY_PATCH_LIST)) {
        return false;
    }
    if (topo >= static_cast<uint32_t>(VK_PRIMITIVE_TOPOLOGY_LINE_LIST_WITH_ADJACENCY) &&
        topo <= static_cast<uint32_t>(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP_WITH_ADJACENCY) &&
        (feature_bits & kVkFeatGeometryShader) == 0ULL) {
        return false;
    }
    if (topo == static_cast<uint32_t>(VK_PRIMITIVE_TOPOLOGY_PATCH_LIST) &&
        (feature_bits & kVkFeatTessellationShader) == 0ULL) {
        return false;
    }
    return true;
}

[[nodiscard]] bool validate_viewports(
    const VulkanHostServices& svc,
    uint32_t first,
    std::span<const VkViewport> vps) noexcept {
    if (vps.empty()) {
        return false;
    }
    if ((svc.host_caps.feature_bits & kVkFeatMultiViewport) == 0ULL &&
        (first != 0u || vps.size() != 1u)) {
        return false;
    }
    if (svc.has_device_limits &&
        (static_cast<uint64_t>(first) + vps.size() > svc.device_limits.maxViewports)) {
        return false;
    }
    for (const VkViewport& v : vps) {
        if (!std::isfinite(v.x) || !std::isfinite(v.y) || !std::isfinite(v.width) ||
            !std::isfinite(v.height) || !std::isfinite(v.minDepth) || !std::isfinite(v.maxDepth)) {
            return false;
        }
        if (v.width <= 0.0f || v.minDepth < 0.0f || v.minDepth > 1.0f ||
            v.maxDepth < 0.0f || v.maxDepth > 1.0f) {
            return false;
        }
        if (svc.has_device_limits) {
            const float max_w = static_cast<float>(svc.device_limits.maxViewportDimensions[0]);
            const float max_h = static_cast<float>(svc.device_limits.maxViewportDimensions[1]);
            const float bmin = svc.device_limits.viewportBoundsRange[0];
            const float bmax = svc.device_limits.viewportBoundsRange[1];
            if (v.width > max_w || std::abs(v.height) > max_h) {
                return false;
            }
            if (v.x < bmin || v.x > bmax || (v.x + v.width) < bmin || (v.x + v.width) > bmax ||
                v.y < bmin || v.y > bmax || (v.y + v.height) < bmin || (v.y + v.height) > bmax) {
                return false;
            }
        }
    }
    return true;
}

[[nodiscard]] bool validate_scissors(
    const VulkanHostServices& svc,
    uint32_t first,
    std::span<const VkRect2D> scs) noexcept {
    if (scs.empty()) {
        return false;
    }
    if ((svc.host_caps.feature_bits & kVkFeatMultiViewport) == 0ULL &&
        (first != 0u || scs.size() != 1u)) {
        return false;
    }
    if (svc.has_device_limits &&
        (static_cast<uint64_t>(first) + scs.size() > svc.device_limits.maxViewports)) {
        return false;
    }
    for (const VkRect2D& s : scs) {
        if (s.offset.x < 0 || s.offset.y < 0) {
            return false;
        }
        if (static_cast<int64_t>(s.offset.x) + static_cast<int64_t>(s.extent.width) >
                std::numeric_limits<int32_t>::max() ||
            static_cast<int64_t>(s.offset.y) + static_cast<int64_t>(s.extent.height) >
                std::numeric_limits<int32_t>::max()) {
            return false;
        }
    }
    return true;
}

template <typename PodT, typename Fn>
[[nodiscard]] VkResult exec_pod_cmd(
    const VulkanHostServices& svc,
    VkWireReader& r,
    VkCommandBuffer cmd_buf,
    Fn fn,
    PodT* out_pod = nullptr) {
    if (fn == nullptr) {
        return VK_ERROR_EXTENSION_NOT_PRESENT;
    }
    PodT p{};
    if (!r.read_pod(p)) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    const uint64_t fbits = svc.host_caps.feature_bits;
    if constexpr (std::is_same_v<PodT, QivVkPodCmdDraw>) {
        fn(cmd_buf, p.vertexCount, p.instanceCount, p.firstVertex, p.firstInstance);
    } else if constexpr (std::is_same_v<PodT, QivVkPodCmdDrawIndexed>) {
        fn(cmd_buf, p.indexCount, p.instanceCount, p.firstIndex, p.vertexOffset, p.firstInstance);
    } else if constexpr (std::is_same_v<PodT, QivVkPodCmdDispatch>) {
        fn(cmd_buf, p.groupCountX, p.groupCountY, p.groupCountZ);
    } else if constexpr (std::is_same_v<PodT, QivVkPodCmdSetLineWidth>) {
        if ((fbits & kVkFeatWideLines) == 0ULL) {
            if (p.lineWidth != 1.0f) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
        } else if (!std::isfinite(p.lineWidth) || p.lineWidth <= 0.0f) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        fn(cmd_buf, p.lineWidth);
    } else if constexpr (std::is_same_v<PodT, QivVkPodCmdSetDepthBias>) {
        if (!std::isfinite(p.depthBiasConstantFactor) || !std::isfinite(p.depthBiasClamp) ||
            !std::isfinite(p.depthBiasSlopeFactor) ||
            ((fbits & kVkFeatDepthBiasClamp) == 0ULL && p.depthBiasClamp != 0.0f)) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        fn(cmd_buf, p.depthBiasConstantFactor, p.depthBiasClamp, p.depthBiasSlopeFactor);
    } else if constexpr (std::is_same_v<PodT, QivVkPodCmdSetDepthBounds>) {
        if (!std::isfinite(p.minDepthBounds) || !std::isfinite(p.maxDepthBounds) ||
            p.minDepthBounds < 0.0f || p.minDepthBounds > 1.0f ||
            p.maxDepthBounds < 0.0f || p.maxDepthBounds > 1.0f ||
            p.minDepthBounds > p.maxDepthBounds) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        fn(cmd_buf, p.minDepthBounds, p.maxDepthBounds);
    } else if constexpr (std::is_same_v<PodT, QivVkPodCmdSetStencilCompareMask>) {
        if (!is_valid_stencil_face_mask(p.faceMask)) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        fn(cmd_buf, static_cast<VkStencilFaceFlags>(p.faceMask), p.compareMask);
    } else if constexpr (std::is_same_v<PodT, QivVkPodCmdSetStencilWriteMask>) {
        if (!is_valid_stencil_face_mask(p.faceMask)) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        fn(cmd_buf, static_cast<VkStencilFaceFlags>(p.faceMask), p.writeMask);
    } else if constexpr (std::is_same_v<PodT, QivVkPodCmdSetStencilReference>) {
        if (!is_valid_stencil_face_mask(p.faceMask)) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        fn(cmd_buf, static_cast<VkStencilFaceFlags>(p.faceMask), p.reference);
    } else if constexpr (std::is_same_v<PodT, QivVkPodCmdSetCullMode>) {
        if (!svc.extended_dynamic_state_enabled ||
            (p.cullMode & ~static_cast<uint32_t>(VK_CULL_MODE_FRONT_AND_BACK)) != 0u) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        fn(cmd_buf, static_cast<VkCullModeFlags>(p.cullMode));
    } else if constexpr (std::is_same_v<PodT, QivVkPodCmdSetFrontFace>) {
        if (!svc.extended_dynamic_state_enabled ||
            p.frontFace > static_cast<uint32_t>(VK_FRONT_FACE_CLOCKWISE)) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        fn(cmd_buf, static_cast<VkFrontFace>(p.frontFace));
    } else if constexpr (std::is_same_v<PodT, QivVkPodCmdSetPrimitiveTopology>) {
        if (!svc.extended_dynamic_state_enabled ||
            !is_valid_primitive_topology(p.primitiveTopology, fbits)) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        fn(cmd_buf, static_cast<VkPrimitiveTopology>(p.primitiveTopology));
    } else if constexpr (std::is_same_v<PodT, QivVkPodCmdSetDepthTestEnable>) {
        if (!svc.extended_dynamic_state_enabled) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        fn(cmd_buf, static_cast<VkBool32>(p.depthTestEnable != 0u ? VK_TRUE : VK_FALSE));
    } else if constexpr (std::is_same_v<PodT, QivVkPodCmdSetDepthWriteEnable>) {
        if (!svc.extended_dynamic_state_enabled) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        fn(cmd_buf, static_cast<VkBool32>(p.depthWriteEnable != 0u ? VK_TRUE : VK_FALSE));
    } else if constexpr (std::is_same_v<PodT, QivVkPodCmdSetDepthCompareOp>) {
        if (!svc.extended_dynamic_state_enabled ||
            p.depthCompareOp > static_cast<uint32_t>(VK_COMPARE_OP_ALWAYS)) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        fn(cmd_buf, static_cast<VkCompareOp>(p.depthCompareOp));
    } else if constexpr (std::is_same_v<PodT, QivVkPodCmdSetDepthBoundsTestEnable>) {
        if (!svc.extended_dynamic_state_enabled ||
            (p.depthBoundsTestEnable != 0u && (fbits & kVkFeatDepthBounds) == 0ULL)) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        fn(cmd_buf, static_cast<VkBool32>(p.depthBoundsTestEnable != 0u ? VK_TRUE : VK_FALSE));
    } else if constexpr (std::is_same_v<PodT, QivVkPodCmdSetStencilTestEnable>) {
        if (!svc.extended_dynamic_state_enabled) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        fn(cmd_buf, static_cast<VkBool32>(p.stencilTestEnable != 0u ? VK_TRUE : VK_FALSE));
    } else if constexpr (std::is_same_v<PodT, QivVkPodCmdSetStencilOp>) {
        if (!svc.extended_dynamic_state_enabled ||
            !is_valid_stencil_face_mask(p.faceMask) ||
            p.failOp > static_cast<uint32_t>(VK_STENCIL_OP_DECREMENT_AND_WRAP) ||
            p.passOp > static_cast<uint32_t>(VK_STENCIL_OP_DECREMENT_AND_WRAP) ||
            p.depthFailOp > static_cast<uint32_t>(VK_STENCIL_OP_DECREMENT_AND_WRAP) ||
            p.compareOp > static_cast<uint32_t>(VK_COMPARE_OP_ALWAYS)) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        fn(cmd_buf, static_cast<VkStencilFaceFlags>(p.faceMask),
           static_cast<VkStencilOp>(p.failOp), static_cast<VkStencilOp>(p.passOp),
           static_cast<VkStencilOp>(p.depthFailOp), static_cast<VkCompareOp>(p.compareOp));
    } else if constexpr (std::is_same_v<PodT, QivVkPodCmdSetRasterizerDiscardEnable>) {
        if (!svc.extended_dynamic_state2_enabled) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        fn(cmd_buf, static_cast<VkBool32>(p.rasterizerDiscardEnable != 0u ? VK_TRUE : VK_FALSE));
    } else if constexpr (std::is_same_v<PodT, QivVkPodCmdSetDepthBiasEnable>) {
        if (!svc.extended_dynamic_state2_enabled) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        fn(cmd_buf, static_cast<VkBool32>(p.depthBiasEnable != 0u ? VK_TRUE : VK_FALSE));
    } else if constexpr (std::is_same_v<PodT, QivVkPodCmdSetPrimitiveRestartEnable>) {
        if (!svc.extended_dynamic_state2_enabled) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        fn(cmd_buf, static_cast<VkBool32>(p.primitiveRestartEnable != 0u ? VK_TRUE : VK_FALSE));
    }
    if (out_pod != nullptr) {
        *out_pod = p;
    }
    return VK_SUCCESS;
}

[[nodiscard]] VkResult replay_single_cmd(
    CmdReplayState& st,
    uint32_t opcode,
    VkWireReader& r) {
    VulkanResourceTable& table = st.table;
    const auto& svc = table.services();
    const auto* vk = svc.vk;
    const VkCommandBuffer cmd_buf = st.cmd_buf;

    // Between suspended and resuming dynamic rendering passes, only vkCmdBeginRendering(RESUMING_BIT)
    // (or ending the command buffer) is valid per VUID-*-suspended.
    if (st.record_state.rendering_suspended &&
        opcode != QIV_VK_OP_vkCmdBeginRendering &&
        opcode != QIV_VK_OP_vkCmdBeginRenderingKHR) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    // Inside a primary command buffer subpass or dynamic rendering instance started with
    // SECONDARY_COMMAND_BUFFERS contents, only vkCmdExecuteCommands and subpass/pass-ending
    // commands are valid (VUID-vkCmd*-commandBuffer-recording).
    if (st.record_state.subpass_uses_secondaries) {
        const bool allowed =
            (opcode == QIV_VK_OP_vkCmdExecuteCommands) ||
            (!st.record_state.in_dynamic_rendering &&
             (opcode == QIV_VK_OP_vkCmdNextSubpass ||
              opcode == QIV_VK_OP_vkCmdNextSubpass2 ||
              opcode == QIV_VK_OP_vkCmdNextSubpass2KHR ||
              opcode == QIV_VK_OP_vkCmdEndRenderPass ||
              opcode == QIV_VK_OP_vkCmdEndRenderPass2 ||
              opcode == QIV_VK_OP_vkCmdEndRenderPass2KHR)) ||
            (st.record_state.in_dynamic_rendering &&
             (opcode == QIV_VK_OP_vkCmdEndRendering ||
              opcode == QIV_VK_OP_vkCmdEndRenderingKHR));
        if (!allowed) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
    }

    switch (opcode) {
        // Draw & dispatch commands (validated against CmdRecordState and per-call GPU TDR DoS bounds)
        case QIV_VK_OP_vkCmdDraw: {
            if (vk->vkCmdDraw == nullptr) {
                return VK_ERROR_EXTENSION_NOT_PRESENT;
            }
            QivVkPodCmdDraw p{};
            if (!r.read_pod(p) || !st.record_state.can_draw()) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            const uint64_t total_verts = uint64_t{p.vertexCount} * uint64_t{p.instanceCount};
            if (p.instanceCount > kMaxInstancesPerDraw ||
                total_verts > kMaxVerticesPerDraw ||
                total_verts > kMaxVerticesPerCmdBuffer - st.total_draw_vertices ||
                uint64_t{p.firstVertex} + uint64_t{p.vertexCount} > std::numeric_limits<uint32_t>::max() ||
                uint64_t{p.firstInstance} + uint64_t{p.instanceCount} > std::numeric_limits<uint32_t>::max()) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            st.total_draw_vertices += total_verts;
            vk->vkCmdDraw(cmd_buf, p.vertexCount, p.instanceCount, p.firstVertex, p.firstInstance);
            return VK_SUCCESS;
        }
        case QIV_VK_OP_vkCmdDrawIndexed: {
            if (vk->vkCmdDrawIndexed == nullptr) {
                return VK_ERROR_EXTENSION_NOT_PRESENT;
            }
            QivVkPodCmdDrawIndexed p{};
            if (!r.read_pod(p) || !st.record_state.can_draw_indexed(p.firstIndex, p.indexCount)) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            const uint64_t total_verts = uint64_t{p.indexCount} * uint64_t{p.instanceCount};
            if (p.instanceCount > kMaxInstancesPerDraw ||
                total_verts > kMaxVerticesPerDraw ||
                total_verts > kMaxVerticesPerCmdBuffer - st.total_draw_vertices ||
                uint64_t{p.firstInstance} + uint64_t{p.instanceCount} > std::numeric_limits<uint32_t>::max()) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            st.total_draw_vertices += total_verts;
            vk->vkCmdDrawIndexed(
                cmd_buf, p.indexCount, p.instanceCount, p.firstIndex, p.vertexOffset, p.firstInstance);
            return VK_SUCCESS;
        }
        case QIV_VK_OP_vkCmdDispatch: {
            if (vk->vkCmdDispatch == nullptr) {
                return VK_ERROR_EXTENSION_NOT_PRESENT;
            }
            QivVkPodCmdDispatch p{};
            if (!r.read_pod(p) || !st.record_state.can_dispatch()) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            if (svc.has_device_limits &&
                (p.groupCountX > svc.device_limits.maxComputeWorkGroupCount[0] ||
                 p.groupCountY > svc.device_limits.maxComputeWorkGroupCount[1] ||
                 p.groupCountZ > svc.device_limits.maxComputeWorkGroupCount[2])) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            uint64_t xy = 0ULL;
            uint64_t xyz = 0ULL;
            if (!checked_mul_u64(uint64_t{p.groupCountX}, uint64_t{p.groupCountY}, xy) ||
                !checked_mul_u64(xy, uint64_t{p.groupCountZ}, xyz) ||
                xyz > kMaxWorkGroupsPerDispatch ||
                xyz > kMaxWorkGroupsPerCmdBuffer - st.total_dispatch_workgroups) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            st.total_dispatch_workgroups += xyz;
            vk->vkCmdDispatch(cmd_buf, p.groupCountX, p.groupCountY, p.groupCountZ);
            return VK_SUCCESS;
        }
        case QIV_VK_OP_vkCmdSetLineWidth: {
            const VkResult r_res = exec_pod_cmd<QivVkPodCmdSetLineWidth>(svc, r, cmd_buf, vk->vkCmdSetLineWidth);
            if (r_res == VK_SUCCESS) {
                st.record_state.note_dyn_state(VulkanResourceTable::DynStateBit::LineWidth);
            }
            return r_res;
        }
        case QIV_VK_OP_vkCmdSetDepthBias: {
            const VkResult r_res = exec_pod_cmd<QivVkPodCmdSetDepthBias>(svc, r, cmd_buf, vk->vkCmdSetDepthBias);
            if (r_res == VK_SUCCESS) {
                st.record_state.note_dyn_state(VulkanResourceTable::DynStateBit::DepthBias);
            }
            return r_res;
        }
        case QIV_VK_OP_vkCmdSetDepthBounds: {
            const VkResult r_res = exec_pod_cmd<QivVkPodCmdSetDepthBounds>(svc, r, cmd_buf, vk->vkCmdSetDepthBounds);
            if (r_res == VK_SUCCESS) {
                st.record_state.note_dyn_state(VulkanResourceTable::DynStateBit::DepthBounds);
            }
            return r_res;
        }
        case QIV_VK_OP_vkCmdSetStencilCompareMask: {
            QivVkPodCmdSetStencilCompareMask p{};
            const VkResult r_res = exec_pod_cmd<QivVkPodCmdSetStencilCompareMask>(
                svc, r, cmd_buf, vk->vkCmdSetStencilCompareMask, &p);
            if (r_res == VK_SUCCESS) {
                st.record_state.note_dyn_state(VulkanResourceTable::DynStateBit::StencilCompareMask);
                st.record_state.dyn_stencil_compare_faces |= p.faceMask;
            }
            return r_res;
        }
        case QIV_VK_OP_vkCmdSetStencilWriteMask: {
            QivVkPodCmdSetStencilWriteMask p{};
            const VkResult r_res = exec_pod_cmd<QivVkPodCmdSetStencilWriteMask>(
                svc, r, cmd_buf, vk->vkCmdSetStencilWriteMask, &p);
            if (r_res == VK_SUCCESS) {
                st.record_state.note_dyn_state(VulkanResourceTable::DynStateBit::StencilWriteMask);
                st.record_state.dyn_stencil_write_faces |= p.faceMask;
            }
            return r_res;
        }
        case QIV_VK_OP_vkCmdSetStencilReference: {
            QivVkPodCmdSetStencilReference p{};
            const VkResult r_res = exec_pod_cmd<QivVkPodCmdSetStencilReference>(
                svc, r, cmd_buf, vk->vkCmdSetStencilReference, &p);
            if (r_res == VK_SUCCESS) {
                st.record_state.note_dyn_state(VulkanResourceTable::DynStateBit::StencilReference);
                st.record_state.dyn_stencil_ref_faces |= p.faceMask;
            }
            return r_res;
        }
        case QIV_VK_OP_vkCmdSetCullMode:
        case QIV_VK_OP_vkCmdSetCullModeEXT: {
            QivVkPodCmdSetCullMode p{};
            const VkResult r_res = exec_pod_cmd<QivVkPodCmdSetCullMode>(
                svc, r, cmd_buf, pick_fn(vk->vkCmdSetCullMode, vk->vkCmdSetCullModeEXT), &p);
            if (r_res == VK_SUCCESS) {
                st.record_state.note_dyn_state(VulkanResourceTable::DynStateBit::CullMode);
                st.record_state.dyn_cull_mode = p.cullMode;
            }
            return r_res;
        }
        case QIV_VK_OP_vkCmdSetFrontFace:
        case QIV_VK_OP_vkCmdSetFrontFaceEXT: {
            const VkResult r_res = exec_pod_cmd<QivVkPodCmdSetFrontFace>(
                svc, r, cmd_buf, pick_fn(vk->vkCmdSetFrontFace, vk->vkCmdSetFrontFaceEXT));
            if (r_res == VK_SUCCESS) {
                st.record_state.note_dyn_state(VulkanResourceTable::DynStateBit::FrontFace);
            }
            return r_res;
        }
        case QIV_VK_OP_vkCmdSetPrimitiveTopology:
        case QIV_VK_OP_vkCmdSetPrimitiveTopologyEXT: {
            auto fn = pick_fn(vk->vkCmdSetPrimitiveTopology, vk->vkCmdSetPrimitiveTopologyEXT);
            if (fn == nullptr) {
                return VK_ERROR_EXTENSION_NOT_PRESENT;
            }
            QivVkPodCmdSetPrimitiveTopology p{};
            if (!r.read_pod(p) || !svc.extended_dynamic_state_enabled ||
                !is_valid_primitive_topology(p.primitiveTopology, svc.host_caps.feature_bits)) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            fn(cmd_buf, static_cast<VkPrimitiveTopology>(p.primitiveTopology));
            st.record_state.note_dyn_state(VulkanResourceTable::DynStateBit::PrimitiveTopology);
            st.record_state.dyn_topo_set = true;
            st.record_state.dyn_topo = p.primitiveTopology;
            return VK_SUCCESS;
        }
        case QIV_VK_OP_vkCmdSetDepthTestEnable:
        case QIV_VK_OP_vkCmdSetDepthTestEnableEXT: {
            QivVkPodCmdSetDepthTestEnable p{};
            const VkResult r_res = exec_pod_cmd<QivVkPodCmdSetDepthTestEnable>(
                svc, r, cmd_buf, pick_fn(vk->vkCmdSetDepthTestEnable, vk->vkCmdSetDepthTestEnableEXT), &p);
            if (r_res == VK_SUCCESS) {
                st.record_state.note_dyn_state(VulkanResourceTable::DynStateBit::DepthTestEnable);
                st.record_state.dyn_depth_test_enable = (p.depthTestEnable != 0u);
            }
            return r_res;
        }
        case QIV_VK_OP_vkCmdSetDepthWriteEnable:
        case QIV_VK_OP_vkCmdSetDepthWriteEnableEXT: {
            const VkResult r_res = exec_pod_cmd<QivVkPodCmdSetDepthWriteEnable>(
                svc, r, cmd_buf, pick_fn(vk->vkCmdSetDepthWriteEnable, vk->vkCmdSetDepthWriteEnableEXT));
            if (r_res == VK_SUCCESS) {
                st.record_state.note_dyn_state(VulkanResourceTable::DynStateBit::DepthWriteEnable);
            }
            return r_res;
        }
        case QIV_VK_OP_vkCmdSetDepthCompareOp:
        case QIV_VK_OP_vkCmdSetDepthCompareOpEXT: {
            const VkResult r_res = exec_pod_cmd<QivVkPodCmdSetDepthCompareOp>(
                svc, r, cmd_buf, pick_fn(vk->vkCmdSetDepthCompareOp, vk->vkCmdSetDepthCompareOpEXT));
            if (r_res == VK_SUCCESS) {
                st.record_state.note_dyn_state(VulkanResourceTable::DynStateBit::DepthCompareOp);
            }
            return r_res;
        }
        case QIV_VK_OP_vkCmdSetDepthBoundsTestEnable:
        case QIV_VK_OP_vkCmdSetDepthBoundsTestEnableEXT: {
            QivVkPodCmdSetDepthBoundsTestEnable p{};
            const VkResult r_res = exec_pod_cmd<QivVkPodCmdSetDepthBoundsTestEnable>(
                svc, r, cmd_buf, pick_fn(vk->vkCmdSetDepthBoundsTestEnable, vk->vkCmdSetDepthBoundsTestEnableEXT), &p);
            if (r_res == VK_SUCCESS) {
                st.record_state.note_dyn_state(VulkanResourceTable::DynStateBit::DepthBoundsTestEnable);
                st.record_state.dyn_depth_bounds_test_enable = (p.depthBoundsTestEnable != 0u);
            }
            return r_res;
        }
        case QIV_VK_OP_vkCmdSetStencilTestEnable:
        case QIV_VK_OP_vkCmdSetStencilTestEnableEXT: {
            QivVkPodCmdSetStencilTestEnable p{};
            const VkResult r_res = exec_pod_cmd<QivVkPodCmdSetStencilTestEnable>(
                svc, r, cmd_buf, pick_fn(vk->vkCmdSetStencilTestEnable, vk->vkCmdSetStencilTestEnableEXT), &p);
            if (r_res == VK_SUCCESS) {
                st.record_state.note_dyn_state(VulkanResourceTable::DynStateBit::StencilTestEnable);
                st.record_state.dyn_stencil_test_enable = (p.stencilTestEnable != 0u);
            }
            return r_res;
        }
        case QIV_VK_OP_vkCmdSetStencilOp:
        case QIV_VK_OP_vkCmdSetStencilOpEXT: {
            QivVkPodCmdSetStencilOp p{};
            const VkResult r_res = exec_pod_cmd<QivVkPodCmdSetStencilOp>(
                svc, r, cmd_buf, pick_fn(vk->vkCmdSetStencilOp, vk->vkCmdSetStencilOpEXT), &p);
            if (r_res == VK_SUCCESS) {
                st.record_state.note_dyn_state(VulkanResourceTable::DynStateBit::StencilOp);
                st.record_state.dyn_stencil_op_faces |= p.faceMask;
            }
            return r_res;
        }
        case QIV_VK_OP_vkCmdSetRasterizerDiscardEnable:
        case QIV_VK_OP_vkCmdSetRasterizerDiscardEnableEXT: {
            QivVkPodCmdSetRasterizerDiscardEnable p{};
            const VkResult r_res = exec_pod_cmd<QivVkPodCmdSetRasterizerDiscardEnable>(
                svc, r, cmd_buf, pick_fn(vk->vkCmdSetRasterizerDiscardEnable, vk->vkCmdSetRasterizerDiscardEnableEXT), &p);
            if (r_res == VK_SUCCESS) {
                st.record_state.note_dyn_state(VulkanResourceTable::DynStateBit::RasterizerDiscardEnable);
                st.record_state.dyn_rasterizer_discard = (p.rasterizerDiscardEnable != 0u);
            }
            return r_res;
        }
        case QIV_VK_OP_vkCmdSetDepthBiasEnable:
        case QIV_VK_OP_vkCmdSetDepthBiasEnableEXT: {
            QivVkPodCmdSetDepthBiasEnable p{};
            const VkResult r_res = exec_pod_cmd<QivVkPodCmdSetDepthBiasEnable>(
                svc, r, cmd_buf, pick_fn(vk->vkCmdSetDepthBiasEnable, vk->vkCmdSetDepthBiasEnableEXT), &p);
            if (r_res == VK_SUCCESS) {
                st.record_state.note_dyn_state(VulkanResourceTable::DynStateBit::DepthBiasEnable);
                st.record_state.dyn_depth_bias_enable = (p.depthBiasEnable != 0u);
            }
            return r_res;
        }
        case QIV_VK_OP_vkCmdSetPrimitiveRestartEnable:
        case QIV_VK_OP_vkCmdSetPrimitiveRestartEnableEXT: {
            auto fn = pick_fn(vk->vkCmdSetPrimitiveRestartEnable, vk->vkCmdSetPrimitiveRestartEnableEXT);
            if (fn == nullptr) {
                return VK_ERROR_EXTENSION_NOT_PRESENT;
            }
            QivVkPodCmdSetPrimitiveRestartEnable p{};
            if (!r.read_pod(p) || !svc.extended_dynamic_state2_enabled) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            const bool en = (p.primitiveRestartEnable != 0u);
            fn(cmd_buf, static_cast<VkBool32>(en ? VK_TRUE : VK_FALSE));
            st.record_state.note_dyn_state(VulkanResourceTable::DynStateBit::PrimitiveRestartEnable);
            st.record_state.dyn_restart_set = true;
            st.record_state.dyn_restart = en;
            return VK_SUCCESS;
        }

        // Resource-bearing POD commands (11 opcodes)
        case QIV_VK_OP_vkCmdBindIndexBuffer: {
            QivVkPodCmdBindIndexBuffer p{};
            if (!r.read_pod(p)) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            const VulkanResourceTable::BufferEntry* buf = nullptr;
            if (const VkResult br = lookup_usable_buffer(table, p.buffer, buf, &st.resources); br != VK_SUCCESS) {
                return br;
            }
            uint64_t idx_align = 0ULL;
            if (p.indexType == static_cast<uint32_t>(VK_INDEX_TYPE_UINT16)) {
                idx_align = 2ULL;
            } else if (p.indexType == static_cast<uint32_t>(VK_INDEX_TYPE_UINT32)) {
                idx_align = 4ULL;
            } else {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            if ((svc.physical_device != VK_NULL_HANDLE &&
                 (buf->usage & VK_BUFFER_USAGE_INDEX_BUFFER_BIT) == 0u) ||
                (p.offset % idx_align) != 0ULL || p.offset >= buf->size) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            vk->vkCmdBindIndexBuffer(cmd_buf, buf->handle, p.offset, static_cast<VkIndexType>(p.indexType));
            st.record_state.index_buffer = p.buffer;
            st.record_state.index_bytes_available = buf->size - p.offset;
            st.record_state.index_stride = static_cast<uint32_t>(idx_align);
            return VK_SUCCESS;
        }
        case QIV_VK_OP_vkCmdDrawIndirect: {
            QivVkPodCmdDrawIndirect p{};
            if (!r.read_pod(p) || !st.record_state.can_draw()) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            const VulkanResourceTable::BufferEntry* buf = nullptr;
            if (const VkResult br = lookup_usable_buffer(table, p.buffer, buf, &st.resources); br != VK_SUCCESS) {
                return br;
            }
            if ((buf->usage & VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT) == 0u ||
                p.drawCount > kMaxIndirectDrawsPerCmd ||
                !validate_indirect_span(buf->size, p.offset, p.drawCount, p.stride, 16ULL)) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            if (svc.has_device_limits && p.drawCount > svc.device_limits.maxDrawIndirectCount) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            if (svc.physical_device != VK_NULL_HANDLE &&
                p.drawCount > 1u &&
                (svc.host_caps.feature_bits & kVkFeatMultiDrawIndirect) == 0ULL) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            if (p.drawCount > 0u) {
                st.indirect_ops.push_back(VulkanResourceTable::RecordedIndirectOp{
                    .kind = VulkanResourceTable::RecordedIndirectOp::Kind::DrawIndirect,
                    .buffer_id = p.buffer,
                    .offset = p.offset,
                    .draw_count = p.drawCount,
                    .stride = p.stride,
                    .count_buffer_id = 0ULL,
                    .count_offset = 0ULL,
                });
            }
            vk->vkCmdDrawIndirect(cmd_buf, buf->handle, p.offset, p.drawCount, p.stride);
            return VK_SUCCESS;
        }
        case QIV_VK_OP_vkCmdDrawIndexedIndirect: {
            QivVkPodCmdDrawIndexedIndirect p{};
            if (!r.read_pod(p) || !st.record_state.can_draw_indexed_indirect()) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            const VulkanResourceTable::BufferEntry* buf = nullptr;
            if (const VkResult br = lookup_usable_buffer(table, p.buffer, buf, &st.resources); br != VK_SUCCESS) {
                return br;
            }
            if ((buf->usage & VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT) == 0u ||
                p.drawCount > kMaxIndirectDrawsPerCmd ||
                !validate_indirect_span(buf->size, p.offset, p.drawCount, p.stride, 20ULL)) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            if (svc.has_device_limits && p.drawCount > svc.device_limits.maxDrawIndirectCount) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            if (svc.physical_device != VK_NULL_HANDLE &&
                p.drawCount > 1u &&
                (svc.host_caps.feature_bits & kVkFeatMultiDrawIndirect) == 0ULL) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            if (p.drawCount > 0u) {
                st.indirect_ops.push_back(VulkanResourceTable::RecordedIndirectOp{
                    .kind = VulkanResourceTable::RecordedIndirectOp::Kind::DrawIndexedIndirect,
                    .buffer_id = p.buffer,
                    .offset = p.offset,
                    .draw_count = p.drawCount,
                    .stride = p.stride,
                    .count_buffer_id = 0ULL,
                    .count_offset = 0ULL,
                });
            }
            vk->vkCmdDrawIndexedIndirect(cmd_buf, buf->handle, p.offset, p.drawCount, p.stride);
            return VK_SUCCESS;
        }
        case QIV_VK_OP_vkCmdDrawIndirectCount:
        case QIV_VK_OP_vkCmdDrawIndirectCountKHR: {
            auto fn = pick_fn(vk->vkCmdDrawIndirectCount, vk->vkCmdDrawIndirectCountKHR);
            if (fn == nullptr) {
                return VK_ERROR_EXTENSION_NOT_PRESENT;
            }
            QivVkPodCmdDrawIndirectCount p{};
            if (!r.read_pod(p) || !st.record_state.can_draw()) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            if (svc.physical_device != VK_NULL_HANDLE &&
                (svc.host_caps.vk12_feature_bits & kVk12FeatDrawIndirectCount) == 0ULL) {
                return VK_ERROR_FEATURE_NOT_PRESENT;
            }
            const VulkanResourceTable::BufferEntry* buf = nullptr;
            const VulkanResourceTable::BufferEntry* cnt = nullptr;
            if (const VkResult br = lookup_usable_buffer(table, p.buffer, buf, &st.resources); br != VK_SUCCESS) {
                return br;
            }
            if (const VkResult cr = lookup_usable_buffer(table, p.countBuffer, cnt, &st.resources); cr != VK_SUCCESS) {
                return cr;
            }
            if ((buf->usage & VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT) == 0u ||
                (cnt->usage & VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT) == 0u ||
                p.maxDrawCount > kMaxIndirectDrawsPerCmd ||
                (svc.has_device_limits && p.maxDrawCount > svc.device_limits.maxDrawIndirectCount) ||
                !validate_buffer_span(cnt->size, p.countBufferOffset, 4ULL, false, 4ULL) ||
                !validate_indirect_span(buf->size, p.offset, p.maxDrawCount, p.stride, 16ULL, true)) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            if (p.maxDrawCount > 0u) {
                st.indirect_ops.push_back(VulkanResourceTable::RecordedIndirectOp{
                    .kind = VulkanResourceTable::RecordedIndirectOp::Kind::DrawIndirectCount,
                    .buffer_id = p.buffer,
                    .offset = p.offset,
                    .draw_count = p.maxDrawCount,
                    .stride = p.stride,
                    .count_buffer_id = p.countBuffer,
                    .count_offset = p.countBufferOffset,
                });
            }
            fn(cmd_buf, buf->handle, p.offset, cnt->handle, p.countBufferOffset, p.maxDrawCount, p.stride);
            return VK_SUCCESS;
        }
        case QIV_VK_OP_vkCmdDrawIndexedIndirectCount:
        case QIV_VK_OP_vkCmdDrawIndexedIndirectCountKHR: {
            auto fn = pick_fn(vk->vkCmdDrawIndexedIndirectCount, vk->vkCmdDrawIndexedIndirectCountKHR);
            if (fn == nullptr) {
                return VK_ERROR_EXTENSION_NOT_PRESENT;
            }
            QivVkPodCmdDrawIndexedIndirectCount p{};
            if (!r.read_pod(p) || !st.record_state.can_draw_indexed_indirect()) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            if (svc.physical_device != VK_NULL_HANDLE &&
                (svc.host_caps.vk12_feature_bits & kVk12FeatDrawIndirectCount) == 0ULL) {
                return VK_ERROR_FEATURE_NOT_PRESENT;
            }
            const VulkanResourceTable::BufferEntry* buf = nullptr;
            const VulkanResourceTable::BufferEntry* cnt = nullptr;
            if (const VkResult br = lookup_usable_buffer(table, p.buffer, buf, &st.resources); br != VK_SUCCESS) {
                return br;
            }
            if (const VkResult cr = lookup_usable_buffer(table, p.countBuffer, cnt, &st.resources); cr != VK_SUCCESS) {
                return cr;
            }
            if ((buf->usage & VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT) == 0u ||
                (cnt->usage & VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT) == 0u ||
                p.maxDrawCount > kMaxIndirectDrawsPerCmd ||
                (svc.has_device_limits && p.maxDrawCount > svc.device_limits.maxDrawIndirectCount) ||
                !validate_buffer_span(cnt->size, p.countBufferOffset, 4ULL, false, 4ULL) ||
                !validate_indirect_span(buf->size, p.offset, p.maxDrawCount, p.stride, 20ULL, true)) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            if (p.maxDrawCount > 0u) {
                st.indirect_ops.push_back(VulkanResourceTable::RecordedIndirectOp{
                    .kind = VulkanResourceTable::RecordedIndirectOp::Kind::DrawIndexedIndirectCount,
                    .buffer_id = p.buffer,
                    .offset = p.offset,
                    .draw_count = p.maxDrawCount,
                    .stride = p.stride,
                    .count_buffer_id = p.countBuffer,
                    .count_offset = p.countBufferOffset,
                });
            }
            fn(cmd_buf, buf->handle, p.offset, cnt->handle, p.countBufferOffset, p.maxDrawCount, p.stride);
            return VK_SUCCESS;
        }
        case QIV_VK_OP_vkCmdDispatchIndirect: {
            QivVkPodCmdDispatchIndirect p{};
            if (!r.read_pod(p) || !st.record_state.can_dispatch()) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            const VulkanResourceTable::BufferEntry* buf = nullptr;
            if (const VkResult br = lookup_usable_buffer(table, p.buffer, buf, &st.resources); br != VK_SUCCESS) {
                return br;
            }
            if ((buf->usage & VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT) == 0u ||
                !validate_buffer_span(buf->size, p.offset, 12ULL, false, 4ULL)) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            st.indirect_ops.push_back(VulkanResourceTable::RecordedIndirectOp{
                .kind = VulkanResourceTable::RecordedIndirectOp::Kind::DispatchIndirect,
                .buffer_id = p.buffer,
                .offset = p.offset,
                .draw_count = 1u,
                .stride = 12u,
                .count_buffer_id = 0ULL,
                .count_offset = 0ULL,
            });
            vk->vkCmdDispatchIndirect(cmd_buf, buf->handle, p.offset);
            return VK_SUCCESS;
        }
        case QIV_VK_OP_vkCmdFillBuffer: {
            QivVkPodCmdFillBuffer p{};
            if (!r.read_pod(p)) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            const VulkanResourceTable::BufferEntry* buf = nullptr;
            if (const VkResult br = lookup_usable_buffer(table, p.dstBuffer, buf, &st.resources); br != VK_SUCCESS) {
                return br;
            }
            if (st.record_state.in_render_pass ||
                (buf->usage & VK_BUFFER_USAGE_TRANSFER_DST_BIT) == 0u ||
                !validate_buffer_span(buf->size, p.dstOffset, p.size, /*allow_whole_size=*/true, 4ULL)) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            vk->vkCmdFillBuffer(cmd_buf, buf->handle, p.dstOffset, p.size, p.data);
            return VK_SUCCESS;
        }
        case QIV_VK_OP_vkCmdBeginQuery: {
            QivVkPodCmdBeginQuery p{};
            if (!r.read_pod(p)) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            const auto* qp = st.record(p.queryPool, RecordedResourceType::QueryPool, table.find_query_pool(p.queryPool));
            if (qp == nullptr || qp->handle == VK_NULL_HANDLE) {
                return VK_ERROR_UNKNOWN;
            }
            if (p.query >= qp->query_count ||
                qp->query_type == static_cast<uint32_t>(VK_QUERY_TYPE_TIMESTAMP) ||
                (p.flags & ~static_cast<uint32_t>(VK_QUERY_CONTROL_PRECISE_BIT)) != 0u ||
                (qp->query_type != static_cast<uint32_t>(VK_QUERY_TYPE_OCCLUSION) && p.flags != 0u) ||
                ((p.flags & static_cast<uint32_t>(VK_QUERY_CONTROL_PRECISE_BIT)) != 0u &&
                 svc.physical_device != VK_NULL_HANDLE &&
                 (svc.host_caps.feature_bits & kVkFeatOcclusionQueryPrecise) == 0ULL)) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            for (const auto& aq : st.active_queries) {
                if (aq.query_type == qp->query_type ||
                    (aq.qp_id == p.queryPool && aq.query == p.query)) {
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
            }
            st.active_queries.push_back(CmdReplayState::ActiveQuery{
                .qp_id = p.queryPool,
                .handle = qp->handle,
                .query = p.query,
                .query_type = qp->query_type,
                .in_render_pass = st.record_state.in_render_pass,
            });
            vk->vkCmdBeginQuery(cmd_buf, qp->handle, p.query, static_cast<VkQueryControlFlags>(p.flags));
            return VK_SUCCESS;
        }
        case QIV_VK_OP_vkCmdEndQuery: {
            QivVkPodCmdEndQuery p{};
            if (!r.read_pod(p)) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            const auto* qp = st.record(p.queryPool, RecordedResourceType::QueryPool, table.find_query_pool(p.queryPool));
            if (qp == nullptr || qp->handle == VK_NULL_HANDLE) {
                return VK_ERROR_UNKNOWN;
            }
            if (p.query >= qp->query_count) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            const auto aq_it = std::find_if(
                st.active_queries.begin(),
                st.active_queries.end(),
                [&](const CmdReplayState::ActiveQuery& aq) noexcept {
                    return aq.qp_id == p.queryPool && aq.query == p.query &&
                           aq.in_render_pass == st.record_state.in_render_pass;
                });
            if (aq_it == st.active_queries.end()) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            st.active_queries.erase(aq_it);
            st.query_ops.push_back(VulkanResourceTable::RecordedQueryOp{
                .op = VulkanResourceTable::RecordedQueryOp::Op::Write,
                .qp_id = p.queryPool,
                .first_query = p.query,
                .query_count = 1u,
            });
            vk->vkCmdEndQuery(cmd_buf, qp->handle, p.query);
            return VK_SUCCESS;
        }
        case QIV_VK_OP_vkCmdResetQueryPool: {
            if (vk->vkCmdResetQueryPool == nullptr) {
                return VK_ERROR_EXTENSION_NOT_PRESENT;
            }
            QivVkPodCmdResetQueryPool p{};
            if (!r.read_pod(p)) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            const auto* qp = st.record(p.queryPool, RecordedResourceType::QueryPool, table.find_query_pool(p.queryPool));
            if (qp == nullptr || qp->handle == VK_NULL_HANDLE) {
                return VK_ERROR_UNKNOWN;
            }
            if (st.record_state.in_render_pass ||
                p.firstQuery >= qp->query_count || p.queryCount > qp->query_count - p.firstQuery) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            if (p.queryCount == 0u) {
                return VK_SUCCESS;
            }
            for (const auto& aq : st.active_queries) {
                if (aq.qp_id == p.queryPool &&
                    aq.query >= p.firstQuery && aq.query - p.firstQuery < p.queryCount) {
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
            }
            st.query_ops.push_back(VulkanResourceTable::RecordedQueryOp{
                .op = VulkanResourceTable::RecordedQueryOp::Op::Reset,
                .qp_id = p.queryPool,
                .first_query = p.firstQuery,
                .query_count = p.queryCount,
            });
            vk->vkCmdResetQueryPool(cmd_buf, qp->handle, p.firstQuery, p.queryCount);
            return VK_SUCCESS;
        }
        case QIV_VK_OP_vkCmdWriteTimestamp: {
            QivVkPodCmdWriteTimestamp p{};
            if (!r.read_pod(p)) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            const auto* qp = st.record(p.queryPool, RecordedResourceType::QueryPool, table.find_query_pool(p.queryPool));
            if (qp == nullptr || qp->handle == VK_NULL_HANDLE) {
                return VK_ERROR_UNKNOWN;
            }
            if (p.query >= qp->query_count ||
                !validate_stage_access_v1(p.pipelineStage, 0u, svc) ||
                std::popcount(p.pipelineStage) != 1 ||
                p.pipelineStage == static_cast<uint32_t>(VK_PIPELINE_STAGE_HOST_BIT) ||
                qp->query_type != static_cast<uint32_t>(VK_QUERY_TYPE_TIMESTAMP)) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            st.query_ops.push_back(VulkanResourceTable::RecordedQueryOp{
                .op = VulkanResourceTable::RecordedQueryOp::Op::Write,
                .qp_id = p.queryPool,
                .first_query = p.query,
                .query_count = 1u,
            });
            vk->vkCmdWriteTimestamp(
                cmd_buf, static_cast<VkPipelineStageFlagBits>(p.pipelineStage), qp->handle, p.query);
            return VK_SUCCESS;
        }

        // Pipeline / descriptor / push constants / vertex buffers / dynamic state
        case QIV_VK_OP_vkCmdBindPipeline: {
            uint32_t bind_point = 0u;
            uint64_t pipe_id = 0ULL;
            if (!r.read_pod(bind_point) || !r.read_pod(pipe_id)) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            if (!is_valid_bind_point(bind_point)) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            const auto* pipe = st.record(pipe_id, RecordedResourceType::Pipeline, table.find_pipeline(pipe_id));
            if (pipe == nullptr || pipe->handle == VK_NULL_HANDLE) {
                return VK_ERROR_UNKNOWN;
            }
            if (pipe->bind_point != bind_point) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            vk->vkCmdBindPipeline(cmd_buf, static_cast<VkPipelineBindPoint>(bind_point), pipe->handle);
            if (bind_point == static_cast<uint32_t>(VK_PIPELINE_BIND_POINT_GRAPHICS)) {
                using D = VulkanResourceTable::DynStateBit;
                st.record_state.gfx_pipeline = pipe_id;
                st.record_state.gfx_uses_dynamic_rendering = pipe->uses_dynamic_rendering;
                st.record_state.gfx_render_pass_subpass = pipe->render_pass_subpass;
                st.record_state.gfx_render_pass_compat_sig = pipe->render_pass_compat_sig;
                st.record_state.gfx_rasterization_samples = pipe->rasterization_samples;
                st.record_state.gfx_dyn_view_mask = pipe->dyn_rendering_view_mask;
                st.record_state.gfx_dyn_color_formats = pipe->dyn_rendering_color_formats;
                st.record_state.gfx_dyn_depth_format = pipe->dyn_rendering_depth_format;
                st.record_state.gfx_dyn_stencil_format = pipe->dyn_rendering_stencil_format;
                st.record_state.gfx_primitive_topology = pipe->primitive_topology;
                st.record_state.gfx_primitive_restart_enable = pipe->primitive_restart_enable;
                st.record_state.gfx_dyn_primitive_topology = pipe->dyn_primitive_topology;
                st.record_state.gfx_dyn_primitive_restart = pipe->dyn_primitive_restart;
                st.record_state.gfx_dynamic_state_mask = pipe->dynamic_state_mask;
                st.record_state.gfx_static_viewport_count = pipe->static_viewport_count;
                st.record_state.gfx_static_scissor_count = pipe->static_scissor_count;
                st.record_state.gfx_static_polygon_mode = pipe->static_polygon_mode;
                st.record_state.gfx_static_cull_mode = pipe->static_cull_mode;
                st.record_state.gfx_static_rasterizer_discard = pipe->static_rasterizer_discard;
                st.record_state.gfx_static_depth_bias_enable = pipe->static_depth_bias_enable;
                st.record_state.gfx_static_depth_test_enable = pipe->static_depth_test_enable;
                st.record_state.gfx_static_depth_bounds_test_enable = pipe->static_depth_bounds_test_enable;
                st.record_state.gfx_static_stencil_test_enable = pipe->static_stencil_test_enable;
                st.record_state.gfx_uses_blend_constants = pipe->uses_blend_constants;
                st.record_state.gfx_has_geom_or_tess = pipe->has_geom_or_tess;
                st.record_state.gfx_can_emit_point_size = pipe->can_emit_point_size;
                // Binding a graphics pipeline disturbs every dynamic state not enabled on that pipeline
                // and starts a fresh window for VUID-vkCmdDraw*-None-08608.
                st.record_state.dyn_state_set_mask &= pipe->dynamic_state_mask;
                st.record_state.dyn_state_set_since_bind_mask = 0u;
                if (!st.record_state.gfx_has_dyn(D::PrimitiveTopology)) {
                    st.record_state.dyn_topo_set = false;
                }
                if (!st.record_state.gfx_has_dyn(D::PrimitiveRestartEnable)) {
                    st.record_state.dyn_restart_set = false;
                }
                if (!st.record_state.gfx_has_dyn(D::Viewport)) {
                    st.record_state.dyn_viewport_mask = 0u;
                }
                if (!st.record_state.gfx_has_dyn(D::Scissor)) {
                    st.record_state.dyn_scissor_mask = 0u;
                }
                if (!st.record_state.gfx_has_dyn(D::ViewportWithCount)) {
                    st.record_state.dyn_vp_count = 0u;
                }
                if (!st.record_state.gfx_has_dyn(D::ScissorWithCount)) {
                    st.record_state.dyn_sc_count = 0u;
                }
                if (!st.record_state.gfx_has_dyn(D::StencilCompareMask)) {
                    st.record_state.dyn_stencil_compare_faces = 0u;
                }
                if (!st.record_state.gfx_has_dyn(D::StencilWriteMask)) {
                    st.record_state.dyn_stencil_write_faces = 0u;
                }
                if (!st.record_state.gfx_has_dyn(D::StencilReference)) {
                    st.record_state.dyn_stencil_ref_faces = 0u;
                }
                if (!st.record_state.gfx_has_dyn(D::StencilOp)) {
                    st.record_state.dyn_stencil_op_faces = 0u;
                }
                if (!st.record_state.gfx_has_dyn(D::VertexInputBindingStride)) {
                    st.record_state.dyn_vertex_stride_set.clear();
                    st.record_state.dyn_vertex_strides.clear();
                }
                st.record_state.vertex_bindings_needed = pipe->vertex_bindings_needed;
                st.record_state.gfx_vertex_binding_min_stride = pipe->vertex_binding_min_stride;
                st.record_state.gfx_pipeline_layout = pipe->layout_def;
                st.record_state.gfx_used_sets = pipe->used_descriptor_sets;
                st.record_state.gfx_used_bindings = pipe->used_bindings;
            } else if (bind_point == static_cast<uint32_t>(VK_PIPELINE_BIND_POINT_COMPUTE)) {
                st.record_state.compute_pipeline = pipe_id;
                st.record_state.compute_dispatch_base_allowed = pipe->allow_dispatch_base;
                st.record_state.compute_pipeline_layout = pipe->layout_def;
                st.record_state.compute_used_sets = pipe->used_descriptor_sets;
                st.record_state.compute_used_bindings = pipe->used_bindings;
            }
            return VK_SUCCESS;
        }
        case QIV_VK_OP_vkCmdBindDescriptorSets: {
            uint32_t bind_point = 0u;
            uint64_t layout_id = 0ULL;
            uint32_t first_set = 0u;
            std::vector<uint64_t> set_ids;
            std::vector<uint32_t> dyn_offsets;
            if (!r.read_pod(bind_point) || !r.read_pod(layout_id) || !r.read_pod(first_set) ||
                !r.read_array(set_ids, kMaxWireArray) || !r.read_array(dyn_offsets, kMaxWireArray) ||
                set_ids.empty() || !is_valid_bind_point(bind_point)) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            const auto* layout = st.record(layout_id, RecordedResourceType::PipelineLayout, table.find_pipeline_layout(layout_id));
            if (layout == nullptr || layout->handle == VK_NULL_HANDLE || !layout->def) {
                return VK_ERROR_UNKNOWN;
            }
            if (first_set > layout->def->set_layouts.size() ||
                set_ids.size() > layout->def->set_layouts.size() - first_set) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            std::vector<VkDescriptorSet> sets;
            sets.reserve(set_ids.size());
            size_t expected_dyn_offsets = 0u;
            for (size_t k = 0u; k < set_ids.size(); ++k) {
                const uint64_t id = set_ids[k];
                const auto* ds = table.find_descriptor_set(id);
                if (ds == nullptr || ds->handle == VK_NULL_HANDLE) {
                    return VK_ERROR_UNKNOWN;
                }
                const auto& expected_def = layout->def->set_layouts[first_set + k];
                if (!ds->layout_def || !expected_def || !(*ds->layout_def == *expected_def)) {
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
                for (const auto& [b_idx, spec] : expected_def->bindings) {
                    (void)b_idx;
                    if (spec.descriptor_type == static_cast<uint32_t>(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC) ||
                        spec.descriptor_type == static_cast<uint32_t>(VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC)) {
                        expected_dyn_offsets += spec.descriptor_count;
                    }
                }
                if (!st.resources.contains(id)) {
                    if (!descriptor_resources_live(table, *ds, &st.touched_sc_set)) {
                        return VK_ERROR_INITIALIZATION_FAILED;
                    }
                    st.resources.try_emplace(id, RecordedResource{
                        RecordedResourceType::DescriptorSet, ds->update_generation});
                }
                sets.push_back(ds->handle);
            }
            if (dyn_offsets.size() != expected_dyn_offsets) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            vk->vkCmdBindDescriptorSets(
                cmd_buf,
                static_cast<VkPipelineBindPoint>(bind_point),
                layout->handle,
                first_set,
                static_cast<uint32_t>(sets.size()),
                sets.empty() ? nullptr : sets.data(),
                static_cast<uint32_t>(dyn_offsets.size()),
                dyn_offsets.empty() ? nullptr : dyn_offsets.data());
            auto& bound_map =
                (bind_point == static_cast<uint32_t>(VK_PIPELINE_BIND_POINT_GRAPHICS))
                    ? st.record_state.gfx_bound_sets
                    : st.record_state.compute_bound_sets;
            const uint32_t end_set = first_set + static_cast<uint32_t>(set_ids.size());
            for (auto it = bound_map.begin(); it != bound_map.end();) {
                if (it->first < first_set || it->first >= end_set) {
                    if (!it->second.bound_layout ||
                        !it->second.bound_layout->compatible_for_set(*layout->def, it->first)) {
                        it = bound_map.erase(it);
                        continue;
                    }
                }
                ++it;
            }
            for (size_t k = 0u; k < set_ids.size(); ++k) {
                bound_map[first_set + static_cast<uint32_t>(k)] = CmdRecordState::BoundDescriptorSet{
                    .set_id = set_ids[k],
                    .bound_layout = layout->def,
                };
            }
            return VK_SUCCESS;
        }
        case QIV_VK_OP_vkCmdPushConstants: {
            uint64_t layout_id = 0ULL;
            uint32_t stage_flags = 0u;
            uint32_t offset = 0u;
            std::span<const uint8_t> vals;
            if (!r.read_pod(layout_id) || !r.read_pod(stage_flags) || !r.read_pod(offset) ||
                !r.read_bytes(vals, 65536u)) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            const auto* layout = st.record(layout_id, RecordedResourceType::PipelineLayout, table.find_pipeline_layout(layout_id));
            if (layout == nullptr || layout->handle == VK_NULL_HANDLE || !layout->def) {
                return VK_ERROR_UNKNOWN;
            }
            if (!push_constants_valid(
                    layout->def->push_ranges, stage_flags, offset, static_cast<uint32_t>(vals.size()))) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            vk->vkCmdPushConstants(
                cmd_buf,
                layout->handle,
                static_cast<VkShaderStageFlags>(stage_flags),
                offset,
                static_cast<uint32_t>(vals.size()),
                vals.data());
            return VK_SUCCESS;
        }
        case QIV_VK_OP_vkCmdBindVertexBuffers: {
            uint32_t first_binding = 0u;
            std::vector<uint64_t> buf_ids;
            std::vector<uint64_t> offsets;
            if (!r.read_pod(first_binding) ||
                !r.read_array(buf_ids, 256u) ||
                !r.read_array(offsets, 256u) ||
                buf_ids.empty() ||
                buf_ids.size() != offsets.size()) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            if (first_binding > st.record_state.max_vertex_input_bindings ||
                buf_ids.size() > static_cast<size_t>(st.record_state.max_vertex_input_bindings - first_binding)) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            std::vector<VkBuffer> bufs;
            bufs.reserve(buf_ids.size());
            for (size_t i = 0u; i < buf_ids.size(); ++i) {
                const VulkanResourceTable::BufferEntry* b = nullptr;
                if (const VkResult br = lookup_usable_buffer(table, buf_ids[i], b, &st.resources); br != VK_SUCCESS) {
                    return br;
                }
                if ((svc.physical_device != VK_NULL_HANDLE &&
                     (b->usage & VK_BUFFER_USAGE_VERTEX_BUFFER_BIT) == 0u) ||
                    offsets[i] >= b->size) {
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
                bufs.push_back(b->handle);
            }
            vk->vkCmdBindVertexBuffers(
                cmd_buf,
                first_binding,
                static_cast<uint32_t>(bufs.size()),
                bufs.empty() ? nullptr : bufs.data(),
                offsets.empty() ? nullptr : offsets.data());
            for (size_t i = 0u; i < buf_ids.size(); ++i) {
                st.record_state.vertex_bindings_bound.set(first_binding + static_cast<uint32_t>(i));
            }
            return VK_SUCCESS;
        }
        case QIV_VK_OP_vkCmdBindVertexBuffers2:
        case QIV_VK_OP_vkCmdBindVertexBuffers2EXT: {
            auto fn = pick_fn(vk->vkCmdBindVertexBuffers2, vk->vkCmdBindVertexBuffers2EXT);
            if (fn == nullptr) {
                return VK_ERROR_EXTENSION_NOT_PRESENT;
            }
            if (!svc.extended_dynamic_state_enabled) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            uint32_t first_binding = 0u;
            std::vector<uint64_t> buf_ids;
            std::vector<uint64_t> offsets;
            std::vector<uint64_t> sizes;
            std::vector<uint64_t> strides;
            if (!r.read_pod(first_binding) ||
                !r.read_array(buf_ids, 256u) ||
                !r.read_array(offsets, 256u) ||
                !r.read_array(sizes, 256u) ||
                !r.read_array(strides, 256u) ||
                buf_ids.empty() ||
                buf_ids.size() != offsets.size() ||
                (!sizes.empty() && sizes.size() != buf_ids.size()) ||
                (!strides.empty() && strides.size() != buf_ids.size())) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            if (first_binding > st.record_state.max_vertex_input_bindings ||
                buf_ids.size() > static_cast<size_t>(st.record_state.max_vertex_input_bindings - first_binding)) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            std::vector<VkBuffer> bufs;
            bufs.reserve(buf_ids.size());
            for (size_t i = 0u; i < buf_ids.size(); ++i) {
                const VulkanResourceTable::BufferEntry* b = nullptr;
                if (const VkResult br = lookup_usable_buffer(table, buf_ids[i], b, &st.resources); br != VK_SUCCESS) {
                    return br;
                }
                if ((svc.physical_device != VK_NULL_HANDLE &&
                     (b->usage & VK_BUFFER_USAGE_VERTEX_BUFFER_BIT) == 0u) ||
                    offsets[i] >= b->size) {
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
                if (!sizes.empty() && sizes[i] != VK_WHOLE_SIZE && sizes[i] > b->size - offsets[i]) {
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
                if (!strides.empty() && svc.has_device_limits &&
                    strides[i] > svc.device_limits.maxVertexInputBindingStride) {
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
                if (!strides.empty() && strides[i] != 0ULL &&
                    st.record_state.gfx_pipeline != 0ULL &&
                    st.record_state.gfx_has_dyn(VulkanResourceTable::DynStateBit::VertexInputBindingStride)) {
                    const uint32_t binding = first_binding + static_cast<uint32_t>(i);
                    if (const auto mit = st.record_state.gfx_vertex_binding_min_stride.find(binding);
                        mit != st.record_state.gfx_vertex_binding_min_stride.end() && strides[i] < mit->second) {
                        return VK_ERROR_INITIALIZATION_FAILED;
                    }
                }
                bufs.push_back(b->handle);
            }
            fn(cmd_buf,
               first_binding,
               static_cast<uint32_t>(bufs.size()),
               bufs.empty() ? nullptr : bufs.data(),
               offsets.empty() ? nullptr : offsets.data(),
               sizes.empty() ? nullptr : sizes.data(),
               strides.empty() ? nullptr : strides.data());
            for (size_t i = 0u; i < buf_ids.size(); ++i) {
                const uint32_t binding = first_binding + static_cast<uint32_t>(i);
                st.record_state.vertex_bindings_bound.set(binding);
                if (!strides.empty()) {
                    st.record_state.dyn_vertex_stride_set.set(binding);
                    st.record_state.dyn_vertex_strides[binding] = strides[i];
                }
            }
            if (!strides.empty()) {
                st.record_state.note_dyn_state(VulkanResourceTable::DynStateBit::VertexInputBindingStride);
            }
            return VK_SUCCESS;
        }
        case QIV_VK_OP_vkCmdSetViewport: {
            uint32_t first = 0u;
            std::vector<vk_wire::WireViewport> w_vps;
            if (!r.read_pod(first) || !r.read_array(w_vps, 256u) || w_vps.empty()) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            std::vector<VkViewport> vps;
            vps.reserve(w_vps.size());
            for (const auto& v : w_vps) {
                vps.push_back(to_vk_viewport(v));
            }
            if (!validate_viewports(svc, first, vps)) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            vk->vkCmdSetViewport(cmd_buf, first, static_cast<uint32_t>(vps.size()), vps.data());
            st.record_state.note_dyn_state(VulkanResourceTable::DynStateBit::Viewport);
            st.record_state.dyn_state_set_mask &= ~static_cast<uint32_t>(VulkanResourceTable::DynStateBit::ViewportWithCount);
            st.record_state.dyn_vp_count = 0u;
            for (size_t i = 0u; i < vps.size() && first + i < 32u; ++i) {
                st.record_state.dyn_viewport_mask |= (1u << (first + static_cast<uint32_t>(i)));
            }
            return VK_SUCCESS;
        }
        case QIV_VK_OP_vkCmdSetScissor: {
            uint32_t first = 0u;
            std::vector<vk_wire::WireRect2D> w_scs;
            if (!r.read_pod(first) || !r.read_array(w_scs, 256u) || w_scs.empty()) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            std::vector<VkRect2D> scs;
            scs.reserve(w_scs.size());
            for (const auto& s : w_scs) {
                scs.push_back(to_vk_rect2d(s));
            }
            if (!validate_scissors(svc, first, scs)) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            vk->vkCmdSetScissor(cmd_buf, first, static_cast<uint32_t>(scs.size()), scs.data());
            st.record_state.note_dyn_state(VulkanResourceTable::DynStateBit::Scissor);
            st.record_state.dyn_state_set_mask &= ~static_cast<uint32_t>(VulkanResourceTable::DynStateBit::ScissorWithCount);
            st.record_state.dyn_sc_count = 0u;
            for (size_t i = 0u; i < scs.size() && first + i < 32u; ++i) {
                st.record_state.dyn_scissor_mask |= (1u << (first + static_cast<uint32_t>(i)));
            }
            return VK_SUCCESS;
        }
        case QIV_VK_OP_vkCmdSetViewportWithCount:
        case QIV_VK_OP_vkCmdSetViewportWithCountEXT: {
            auto fn = pick_fn(vk->vkCmdSetViewportWithCount, vk->vkCmdSetViewportWithCountEXT);
            if (fn == nullptr) {
                return VK_ERROR_EXTENSION_NOT_PRESENT;
            }
            if (!svc.extended_dynamic_state_enabled) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            std::vector<vk_wire::WireViewport> w_vps;
            if (!r.read_array(w_vps, 256u) || w_vps.empty()) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            std::vector<VkViewport> vps;
            vps.reserve(w_vps.size());
            for (const auto& v : w_vps) {
                vps.push_back(to_vk_viewport(v));
            }
            if (!validate_viewports(svc, 0u, vps)) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            fn(cmd_buf, static_cast<uint32_t>(vps.size()), vps.data());
            st.record_state.note_dyn_state(VulkanResourceTable::DynStateBit::ViewportWithCount);
            st.record_state.dyn_state_set_mask &= ~static_cast<uint32_t>(VulkanResourceTable::DynStateBit::Viewport);
            st.record_state.dyn_viewport_mask = 0u;
            st.record_state.dyn_vp_count = static_cast<uint32_t>(vps.size());
            return VK_SUCCESS;
        }
        case QIV_VK_OP_vkCmdSetScissorWithCount:
        case QIV_VK_OP_vkCmdSetScissorWithCountEXT: {
            auto fn = pick_fn(vk->vkCmdSetScissorWithCount, vk->vkCmdSetScissorWithCountEXT);
            if (fn == nullptr) {
                return VK_ERROR_EXTENSION_NOT_PRESENT;
            }
            if (!svc.extended_dynamic_state_enabled) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            std::vector<vk_wire::WireRect2D> w_scs;
            if (!r.read_array(w_scs, 256u) || w_scs.empty()) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            std::vector<VkRect2D> scs;
            scs.reserve(w_scs.size());
            for (const auto& s : w_scs) {
                scs.push_back(to_vk_rect2d(s));
            }
            if (!validate_scissors(svc, 0u, scs)) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            fn(cmd_buf, static_cast<uint32_t>(scs.size()), scs.data());
            st.record_state.note_dyn_state(VulkanResourceTable::DynStateBit::ScissorWithCount);
            st.record_state.dyn_state_set_mask &= ~static_cast<uint32_t>(VulkanResourceTable::DynStateBit::Scissor);
            st.record_state.dyn_scissor_mask = 0u;
            st.record_state.dyn_sc_count = static_cast<uint32_t>(scs.size());
            return VK_SUCCESS;
        }
        case QIV_VK_OP_vkCmdSetBlendConstants: {
            float bc[4]{};
            if (!r.read_pod(bc)) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            vk->vkCmdSetBlendConstants(cmd_buf, bc);
            st.record_state.note_dyn_state(VulkanResourceTable::DynStateBit::BlendConstants);
            return VK_SUCCESS;
        }
        case QIV_VK_OP_vkCmdSetDeviceMask: {
            auto fn = pick_fn(vk->vkCmdSetDeviceMask, vk->vkCmdSetDeviceMaskKHR);
            if (fn == nullptr) {
                return VK_ERROR_EXTENSION_NOT_PRESENT;
            }
            uint32_t mask = 0u;
            if (!r.read_pod(mask) || mask != 1u) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            // QivPlayer logical devices wrap a single physical device (deviceMask is
            // identically 0x1). Inside a render pass — particularly inherited secondary
            // command buffers where VkCommandBufferInheritanceInfo carries no device mask —
            // emitting vkCmdSetDeviceMask(1) is a spec-equivalent no-op and avoids VVL's
            // uninitialized active_render_pass_device_mask check
            // (VUID-vkCmdSetDeviceMask-deviceMask-00111).
            if (!st.record_state.in_render_pass) {
                fn(cmd_buf, mask);
            }
            return VK_SUCCESS;
        }
        case QIV_VK_OP_vkCmdDispatchBase: {
            auto fn = pick_fn(vk->vkCmdDispatchBase, vk->vkCmdDispatchBaseKHR);
            if (fn == nullptr) {
                return VK_ERROR_EXTENSION_NOT_PRESENT;
            }
            uint32_t bx = 0u, by = 0u, bz = 0u, gx = 0u, gy = 0u, gz = 0u;
            if (!r.read_pod(bx) || !r.read_pod(by) || !r.read_pod(bz) ||
                !r.read_pod(gx) || !r.read_pod(gy) || !r.read_pod(gz) ||
                !st.record_state.can_dispatch()) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            if ((bx != 0u || by != 0u || bz != 0u) && !st.record_state.compute_dispatch_base_allowed) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            if (svc.has_device_limits &&
                (uint64_t{bx} + uint64_t{gx} > svc.device_limits.maxComputeWorkGroupCount[0] ||
                 uint64_t{by} + uint64_t{gy} > svc.device_limits.maxComputeWorkGroupCount[1] ||
                 uint64_t{bz} + uint64_t{gz} > svc.device_limits.maxComputeWorkGroupCount[2])) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            uint64_t xy = 0ULL;
            uint64_t xyz = 0ULL;
            if (!checked_mul_u64(uint64_t{gx}, uint64_t{gy}, xy) ||
                !checked_mul_u64(xy, uint64_t{gz}, xyz) ||
                xyz > kMaxWorkGroupsPerDispatch ||
                xyz > kMaxWorkGroupsPerCmdBuffer - st.total_dispatch_workgroups) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            st.total_dispatch_workgroups += xyz;
            fn(cmd_buf, bx, by, bz, gx, gy, gz);
            return VK_SUCCESS;
        }

        // Render passes & dynamic rendering & secondary CBs
        case QIV_VK_OP_vkCmdBeginRenderPass:
        case QIV_VK_OP_vkCmdBeginRenderPass2:
        case QIV_VK_OP_vkCmdBeginRenderPass2KHR: {
            const bool is_v2 = (opcode != QIV_VK_OP_vkCmdBeginRenderPass);
            auto begin2 = pick_fn(vk->vkCmdBeginRenderPass2, vk->vkCmdBeginRenderPass2KHR);
            if (is_v2 && begin2 == nullptr) {
                return VK_ERROR_EXTENSION_NOT_PRESENT;
            }
            if (st.cmd_level != VK_COMMAND_BUFFER_LEVEL_PRIMARY || st.record_state.in_render_pass) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            uint64_t rp_id = 0ULL;
            uint64_t fb_id = 0ULL;
            vk_wire::WireRect2D area{};
            uint32_t contents = 0u;
            std::vector<vk_wire::WireClearValue> w_clears;
            std::vector<uint64_t> imageless_view_ids;
            if (!r.read_pod(rp_id) || !r.read_pod(fb_id) || !r.read_pod(area) ||
                !r.read_pod(contents) || !r.read_array(w_clears, 256u)) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            if (contents != static_cast<uint32_t>(VK_SUBPASS_CONTENTS_INLINE) &&
                contents != static_cast<uint32_t>(VK_SUBPASS_CONTENTS_SECONDARY_COMMAND_BUFFERS)) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            if (is_v2 && !r.read_array(imageless_view_ids, 256u)) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            const auto* rp = st.record(rp_id, RecordedResourceType::RenderPass, table.find_render_pass(rp_id));
            const auto* fb = st.record(fb_id, RecordedResourceType::Framebuffer, table.find_framebuffer(fb_id));
            if (rp == nullptr || rp->handle == VK_NULL_HANDLE ||
                fb == nullptr || fb->handle == VK_NULL_HANDLE) {
                return VK_ERROR_UNKNOWN;
            }

            const VkRect2D render_area = to_vk_rect2d(area);
            if (!fb->contains_render_area(render_area) ||
                !fb->accepts_attachment_overrides(imageless_view_ids.size()) ||
                w_clears.size() < rp->min_clear_value_count) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            if (fb->render_pass_id != rp_id &&
                (!rp->compat_sig || !fb->compat_sig || !(*rp->compat_sig == *fb->compat_sig))) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            auto att_layouts_usage_ok = [&](size_t att_i, uint32_t eff_usage) noexcept -> bool {
                if (eff_usage == 0u) {
                    return true;
                }
                if (att_i < rp->attachment_initial_layouts.size() &&
                    !is_layout_compatible_with_usage(rp->attachment_initial_layouts[att_i], eff_usage)) {
                    return false;
                }
                if (att_i < rp->attachment_final_layouts.size() &&
                    !is_layout_compatible_with_usage(rp->attachment_final_layouts[att_i], eff_usage)) {
                    return false;
                }
                if (att_i < rp->attachment_initial_stencil_layouts.size() &&
                    rp->attachment_initial_stencil_layouts[att_i] != UINT32_MAX &&
                    !is_layout_compatible_with_usage(rp->attachment_initial_stencil_layouts[att_i], eff_usage)) {
                    return false;
                }
                if (att_i < rp->attachment_final_stencil_layouts.size() &&
                    rp->attachment_final_stencil_layouts[att_i] != UINT32_MAX &&
                    !is_layout_compatible_with_usage(rp->attachment_final_stencil_layouts[att_i], eff_usage)) {
                    return false;
                }
                for (const auto& spm : rp->subpasses) {
                    for (const auto& sal : spm.attachment_layouts) {
                        if (sal.attachment == att_i) {
                            if (!is_layout_compatible_with_usage(sal.layout, eff_usage)) {
                                return false;
                            }
                            if (sal.has_stencil_layout &&
                                !is_layout_compatible_with_usage(sal.stencil_layout, eff_usage)) {
                                return false;
                            }
                        }
                    }
                }
                return true;
            };

            std::vector<VkClearValue> clears;
            clears.reserve(w_clears.size());
            for (size_t ci_idx = 0u; ci_idx < w_clears.size(); ++ci_idx) {
                const VkClearValue cv = to_vk_clear_value(w_clears[ci_idx]);
                if (ci_idx < rp->attachment_formats.size() &&
                    is_depth_or_stencil_vk_format(rp->attachment_formats[ci_idx])) {
                    if (!std::isfinite(cv.depthStencil.depth) ||
                        cv.depthStencil.depth < 0.0f || cv.depthStencil.depth > 1.0f) {
                        return VK_ERROR_INITIALIZATION_FAILED;
                    }
                }
                clears.push_back(cv);
            }

            std::vector<VkImageView> att_views;
            if (!imageless_view_ids.empty()) {
                att_views.reserve(imageless_view_ids.size());
                for (size_t i = 0u; i < imageless_view_ids.size(); ++i) {
                    const VulkanResourceTable::ImageViewEntry* v = nullptr;
                    if (const VkResult vr = lookup_usable_image_view(table, imageless_view_ids[i], v, &st.resources);
                        vr != VK_SUCCESS) {
                        return vr;
                    }
                    const bool fb_view_type_ok =
                        (v->view_type == static_cast<uint32_t>(VK_IMAGE_VIEW_TYPE_1D) ||
                         v->view_type == static_cast<uint32_t>(VK_IMAGE_VIEW_TYPE_1D_ARRAY) ||
                         v->view_type == static_cast<uint32_t>(VK_IMAGE_VIEW_TYPE_2D) ||
                         v->view_type == static_cast<uint32_t>(VK_IMAGE_VIEW_TYPE_2D_ARRAY));
                    uint32_t min_att_layers = fb->layers;
                    if (rp->compat_sig) {
                        for (const auto& sp : rp->compat_sig->subpasses) {
                            if (sp.view_mask == 0u) {
                                continue;
                            }
                            const uint32_t need_layers = static_cast<uint32_t>(std::bit_width(sp.view_mask));
                            const auto idx_u32 = static_cast<uint32_t>(i);
                            const bool used =
                                std::find(sp.inputs.begin(), sp.inputs.end(), idx_u32) != sp.inputs.end() ||
                                std::find(sp.colors.begin(), sp.colors.end(), idx_u32) != sp.colors.end() ||
                                std::find(sp.resolves.begin(), sp.resolves.end(), idx_u32) != sp.resolves.end() ||
                                sp.depth_stencil == idx_u32 ||
                                sp.depth_stencil_resolve == idx_u32;
                            if (used && need_layers > min_att_layers) {
                                min_att_layers = need_layers;
                            }
                        }
                    }
                    if (!fb_view_type_ok ||
                        !fb->matches_attachment_extent(i, v->extent) ||
                        !v->identity_swizzle || v->level_count != 1u || v->layer_count < min_att_layers ||
                        (i < rp->attachment_formats.size() && v->format != 0u &&
                         v->format != rp->attachment_formats[i])) {
                        return VK_ERROR_INITIALIZATION_FAILED;
                    }
                    const uint32_t req_usage =
                        (i < rp->attachment_required_usage.size()) ? rp->attachment_required_usage[i] : 0u;
                    if ((req_usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) != 0u &&
                        (v->aspect_mask & VK_IMAGE_ASPECT_COLOR_BIT) == 0u) {
                        return VK_ERROR_INITIALIZATION_FAILED;
                    }
                    if ((req_usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT) != 0u &&
                        (v->aspect_mask & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) == 0u) {
                        return VK_ERROR_INITIALIZATION_FAILED;
                    }
                    att_views.push_back(v->handle);
                    if (const auto* pimg = table.find_image(v->image_id)) {
                        if (i < rp->attachment_samples.size() &&
                            pimg->samples != rp->attachment_samples[i]) {
                            return VK_ERROR_INITIALIZATION_FAILED;
                        }
                        const uint32_t view_eff_usage = (v->usage != 0u) ? v->usage : pimg->usage;
                        if ((req_usage != 0u && (view_eff_usage & req_usage) != req_usage) ||
                            !att_layouts_usage_ok(i, view_eff_usage)) {
                            return VK_ERROR_INITIALIZATION_FAILED;
                        }
                        if (i < fb->imageless_attachment_usages.size() &&
                            (view_eff_usage & fb->imageless_attachment_usages[i]) !=
                                fb->imageless_attachment_usages[i]) {
                            return VK_ERROR_INITIALIZATION_FAILED;
                        }
                        if (i < fb->imageless_attachment_flags.size() &&
                            pimg->flags != fb->imageless_attachment_flags[i]) {
                            return VK_ERROR_INITIALIZATION_FAILED;
                        }
                        const uint32_t init_lay = (i < rp->attachment_initial_layouts.size())
                                                      ? rp->attachment_initial_layouts[i]
                                                      : static_cast<uint32_t>(VK_IMAGE_LAYOUT_UNDEFINED);
                        const bool has_s_init = (i < rp->attachment_initial_stencil_layouts.size() &&
                                                 rp->attachment_initial_stencil_layouts[i] != UINT32_MAX);
                        const uint32_t init_s_lay = has_s_init ? rp->attachment_initial_stencil_layouts[i] : init_lay;
                        if (!st.cb_layouts.check_initial_layout(
                                v->image_id, *pimg, v->aspect_mask,
                                v->base_mip, v->level_count, v->base_layer, v->layer_count,
                                init_lay, has_s_init, init_s_lay)) {
                            return VK_ERROR_INITIALIZATION_FAILED;
                        }
                    }
                    if (i < rp->attachment_final_layouts.size()) {
                        st.mark_swapchain_image(v->image_id, rp->attachment_final_layouts[i]);
                    }
                }
            } else {
                for (size_t i = 0u; i < fb->view_ids.size(); ++i) {
                    const uint64_t vid = fb->view_ids[i];
                    const VulkanResourceTable::ImageViewEntry* v = nullptr;
                    if (const VkResult vr = lookup_usable_image_view(table, vid, v, &st.resources); vr != VK_SUCCESS) {
                        return vr;
                    }
                    if (const auto* pimg = table.find_image(v->image_id)) {
                        const uint32_t view_eff_usage = (v->usage != 0u) ? v->usage : pimg->usage;
                        const uint32_t req_usage =
                            (i < rp->attachment_required_usage.size()) ? rp->attachment_required_usage[i] : 0u;
                        if ((req_usage != 0u && (view_eff_usage & req_usage) != req_usage) ||
                            !att_layouts_usage_ok(i, view_eff_usage)) {
                            return VK_ERROR_INITIALIZATION_FAILED;
                        }
                        const uint32_t init_lay = (i < rp->attachment_initial_layouts.size())
                                                      ? rp->attachment_initial_layouts[i]
                                                      : static_cast<uint32_t>(VK_IMAGE_LAYOUT_UNDEFINED);
                        const bool has_s_init = (i < rp->attachment_initial_stencil_layouts.size() &&
                                                 rp->attachment_initial_stencil_layouts[i] != UINT32_MAX);
                        const uint32_t init_s_lay = has_s_init ? rp->attachment_initial_stencil_layouts[i] : init_lay;
                        if (!st.cb_layouts.check_initial_layout(
                                v->image_id, *pimg, v->aspect_mask,
                                v->base_mip, v->level_count, v->base_layer, v->layer_count,
                                init_lay, has_s_init, init_s_lay)) {
                            return VK_ERROR_INITIALIZATION_FAILED;
                        }
                    }
                }
                for (size_t i = 0u; i < fb->image_ids.size(); ++i) {
                    if (i < rp->attachment_final_layouts.size()) {
                        st.mark_swapchain_image(fb->image_ids[i], rp->attachment_final_layouts[i]);
                    }
                }
            }

            VkRenderPassAttachmentBeginInfo att_bi{};
            att_bi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_ATTACHMENT_BEGIN_INFO;
            att_bi.attachmentCount = static_cast<uint32_t>(att_views.size());
            att_bi.pAttachments = att_views.data();

            VkRenderPassBeginInfo bi{};
            bi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
            bi.pNext = !att_views.empty() ? &att_bi : nullptr;
            bi.renderPass = rp->handle;
            bi.framebuffer = fb->handle;
            bi.renderArea = render_area;
            bi.clearValueCount = static_cast<uint32_t>(clears.size());
            bi.pClearValues = clears.empty() ? nullptr : clears.data();

            if (is_v2) {
                VkSubpassBeginInfo sp_bi{};
                sp_bi.sType = VK_STRUCTURE_TYPE_SUBPASS_BEGIN_INFO;
                sp_bi.contents = static_cast<VkSubpassContents>(contents);
                begin2(cmd_buf, &bi, &sp_bi);
            } else {
                vk->vkCmdBeginRenderPass(cmd_buf, &bi, static_cast<VkSubpassContents>(contents));
            }
            st.record_state.in_render_pass = true;
            st.record_state.in_dynamic_rendering = false;
            st.record_state.subpass_uses_secondaries =
                (contents == static_cast<uint32_t>(VK_SUBPASS_CONTENTS_SECONDARY_COMMAND_BUFFERS));
            st.record_state.active_render_area_known = true;
            st.record_state.active_color_attachment_count_known = true;
            st.record_state.active_render_area = render_area;
            st.record_state.active_rp_layers = (fb->layers > 0u) ? fb->layers : 1u;
            st.record_state.active_rp_subpass_index = 0u;
            st.record_state.active_rp_subpass_count = rp->subpass_count;
            st.record_state.active_rp_id = rp_id;
            st.record_state.active_fb_id = fb_id;
            st.record_state.active_rp_compat_sig = rp->compat_sig;
            st.record_state.active_rp_att_view_ids =
                !imageless_view_ids.empty() ? imageless_view_ids : fb->view_ids;
            if (!rp->subpasses.empty()) {
                for (const auto& sal : rp->subpasses[0].attachment_layouts) {
                    if (sal.attachment < st.record_state.active_rp_att_view_ids.size()) {
                        if (const auto* v = table.find_image_view(st.record_state.active_rp_att_view_ids[sal.attachment])) {
                            if (const auto* pimg = table.find_image(v->image_id)) {
                                st.cb_layouts.set_current_layout(
                                    v->image_id, *pimg, v->aspect_mask,
                                    v->base_mip, v->level_count, v->base_layer, v->layer_count,
                                    sal.layout, sal.has_stencil_layout, sal.stencil_layout);
                            }
                        }
                    }
                }
            }
            st.record_state.active_color_attachment_count =
                !rp->subpasses.empty() ? rp->subpasses[0].color_attachment_count : 0u;
            st.record_state.active_rp_subpass_samples =
                !rp->subpasses.empty() ? rp->subpasses[0].sample_count : 0u;
            return VK_SUCCESS;
        }
        case QIV_VK_OP_vkCmdNextSubpass: {
            uint32_t contents = 0u;
            if (!r.read_pod(contents) || st.cmd_level != VK_COMMAND_BUFFER_LEVEL_PRIMARY ||
                !st.record_state.in_render_pass || st.record_state.in_dynamic_rendering ||
                st.record_state.active_rp_subpass_index + 1u >= st.record_state.active_rp_subpass_count ||
                (contents != static_cast<uint32_t>(VK_SUBPASS_CONTENTS_INLINE) &&
                 contents != static_cast<uint32_t>(VK_SUBPASS_CONTENTS_SECONDARY_COMMAND_BUFFERS))) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            if (std::any_of(st.active_queries.begin(), st.active_queries.end(),
                            [](const CmdReplayState::ActiveQuery& aq) noexcept { return aq.in_render_pass; })) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            vk->vkCmdNextSubpass(cmd_buf, static_cast<VkSubpassContents>(contents));
            ++st.record_state.active_rp_subpass_index;
            if (const auto* active_rp = table.find_render_pass(st.record_state.active_rp_id);
                active_rp != nullptr && st.record_state.active_rp_subpass_index < active_rp->subpasses.size()) {
                const auto& sp_meta = active_rp->subpasses[st.record_state.active_rp_subpass_index];
                st.record_state.active_color_attachment_count = sp_meta.color_attachment_count;
                st.record_state.active_rp_subpass_samples = sp_meta.sample_count;
                for (const auto& sal : sp_meta.attachment_layouts) {
                    if (sal.attachment < st.record_state.active_rp_att_view_ids.size()) {
                        if (const auto* v = table.find_image_view(st.record_state.active_rp_att_view_ids[sal.attachment])) {
                            if (const auto* pimg = table.find_image(v->image_id)) {
                                st.cb_layouts.set_current_layout(
                                    v->image_id, *pimg, v->aspect_mask,
                                    v->base_mip, v->level_count, v->base_layer, v->layer_count,
                                    sal.layout, sal.has_stencil_layout, sal.stencil_layout);
                            }
                        }
                    }
                }
            }
            st.record_state.subpass_uses_secondaries =
                (contents == static_cast<uint32_t>(VK_SUBPASS_CONTENTS_SECONDARY_COMMAND_BUFFERS));
            return VK_SUCCESS;
        }
        case QIV_VK_OP_vkCmdNextSubpass2:
        case QIV_VK_OP_vkCmdNextSubpass2KHR: {
            auto fn = pick_fn(vk->vkCmdNextSubpass2, vk->vkCmdNextSubpass2KHR);
            if (fn == nullptr) {
                return VK_ERROR_EXTENSION_NOT_PRESENT;
            }
            uint32_t contents = 0u;
            if (!r.read_pod(contents) || st.cmd_level != VK_COMMAND_BUFFER_LEVEL_PRIMARY ||
                !st.record_state.in_render_pass || st.record_state.in_dynamic_rendering ||
                st.record_state.active_rp_subpass_index + 1u >= st.record_state.active_rp_subpass_count ||
                (contents != static_cast<uint32_t>(VK_SUBPASS_CONTENTS_INLINE) &&
                 contents != static_cast<uint32_t>(VK_SUBPASS_CONTENTS_SECONDARY_COMMAND_BUFFERS))) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            if (std::any_of(st.active_queries.begin(), st.active_queries.end(),
                            [](const CmdReplayState::ActiveQuery& aq) noexcept { return aq.in_render_pass; })) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            VkSubpassBeginInfo bi{VK_STRUCTURE_TYPE_SUBPASS_BEGIN_INFO, nullptr,
                                  static_cast<VkSubpassContents>(contents)};
            VkSubpassEndInfo ei{VK_STRUCTURE_TYPE_SUBPASS_END_INFO, nullptr};
            fn(cmd_buf, &bi, &ei);
            ++st.record_state.active_rp_subpass_index;
            if (const auto* active_rp = table.find_render_pass(st.record_state.active_rp_id);
                active_rp != nullptr && st.record_state.active_rp_subpass_index < active_rp->subpasses.size()) {
                const auto& sp_meta = active_rp->subpasses[st.record_state.active_rp_subpass_index];
                st.record_state.active_color_attachment_count = sp_meta.color_attachment_count;
                st.record_state.active_rp_subpass_samples = sp_meta.sample_count;
                for (const auto& sal : sp_meta.attachment_layouts) {
                    if (sal.attachment < st.record_state.active_rp_att_view_ids.size()) {
                        if (const auto* v = table.find_image_view(st.record_state.active_rp_att_view_ids[sal.attachment])) {
                            if (const auto* pimg = table.find_image(v->image_id)) {
                                st.cb_layouts.set_current_layout(
                                    v->image_id, *pimg, v->aspect_mask,
                                    v->base_mip, v->level_count, v->base_layer, v->layer_count,
                                    sal.layout, sal.has_stencil_layout, sal.stencil_layout);
                            }
                        }
                    }
                }
            }
            st.record_state.subpass_uses_secondaries =
                (contents == static_cast<uint32_t>(VK_SUBPASS_CONTENTS_SECONDARY_COMMAND_BUFFERS));
            return VK_SUCCESS;
        }
        case QIV_VK_OP_vkCmdEndRenderPass:
            if (st.cmd_level != VK_COMMAND_BUFFER_LEVEL_PRIMARY ||
                !st.record_state.in_render_pass || st.record_state.in_dynamic_rendering ||
                st.record_state.active_rp_subpass_index + 1u != st.record_state.active_rp_subpass_count ||
                std::any_of(st.active_queries.begin(), st.active_queries.end(),
                            [](const CmdReplayState::ActiveQuery& aq) noexcept { return aq.in_render_pass; })) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            vk->vkCmdEndRenderPass(cmd_buf);
            if (const auto* active_rp = table.find_render_pass(st.record_state.active_rp_id)) {
                for (size_t i = 0u; i < st.record_state.active_rp_att_view_ids.size(); ++i) {
                    if (const auto* v = table.find_image_view(st.record_state.active_rp_att_view_ids[i])) {
                        if (const auto* pimg = table.find_image(v->image_id)) {
                            const uint32_t final_lay = (i < active_rp->attachment_final_layouts.size())
                                                           ? active_rp->attachment_final_layouts[i]
                                                           : static_cast<uint32_t>(VK_IMAGE_LAYOUT_UNDEFINED);
                            const bool has_s_fin = (i < active_rp->attachment_final_stencil_layouts.size() &&
                                                    active_rp->attachment_final_stencil_layouts[i] != UINT32_MAX);
                            const uint32_t final_s_lay =
                                has_s_fin ? active_rp->attachment_final_stencil_layouts[i] : final_lay;
                            if (final_lay != static_cast<uint32_t>(VK_IMAGE_LAYOUT_UNDEFINED)) {
                                st.cb_layouts.set_current_layout(
                                    v->image_id, *pimg, v->aspect_mask,
                                    v->base_mip, v->level_count, v->base_layer, v->layer_count,
                                    final_lay, has_s_fin, final_s_lay);
                            }
                        }
                    }
                }
            }
            st.record_state.in_render_pass = false;
            st.record_state.subpass_uses_secondaries = false;
            st.record_state.active_render_area_known = false;
            st.record_state.active_color_attachment_count_known = false;
            st.record_state.active_rp_id = 0ULL;
            st.record_state.active_fb_id = 0ULL;
            st.record_state.active_rp_compat_sig.reset();
            st.record_state.active_rp_att_view_ids.clear();
            st.record_state.active_rp_subpass_index = 0u;
            st.record_state.active_rp_subpass_count = 0u;
            st.record_state.active_color_attachment_count = 0u;
            st.record_state.active_rp_subpass_samples = 0u;
            return VK_SUCCESS;
        case QIV_VK_OP_vkCmdEndRenderPass2:
        case QIV_VK_OP_vkCmdEndRenderPass2KHR: {
            auto fn = pick_fn(vk->vkCmdEndRenderPass2, vk->vkCmdEndRenderPass2KHR);
            if (fn == nullptr) {
                return VK_ERROR_EXTENSION_NOT_PRESENT;
            }
            if (st.cmd_level != VK_COMMAND_BUFFER_LEVEL_PRIMARY ||
                !st.record_state.in_render_pass || st.record_state.in_dynamic_rendering ||
                st.record_state.active_rp_subpass_index + 1u != st.record_state.active_rp_subpass_count ||
                std::any_of(st.active_queries.begin(), st.active_queries.end(),
                            [](const CmdReplayState::ActiveQuery& aq) noexcept { return aq.in_render_pass; })) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            VkSubpassEndInfo ei{VK_STRUCTURE_TYPE_SUBPASS_END_INFO, nullptr};
            fn(cmd_buf, &ei);
            if (const auto* active_rp = table.find_render_pass(st.record_state.active_rp_id)) {
                for (size_t i = 0u; i < st.record_state.active_rp_att_view_ids.size(); ++i) {
                    if (const auto* v = table.find_image_view(st.record_state.active_rp_att_view_ids[i])) {
                        if (const auto* pimg = table.find_image(v->image_id)) {
                            const uint32_t final_lay = (i < active_rp->attachment_final_layouts.size())
                                                           ? active_rp->attachment_final_layouts[i]
                                                           : static_cast<uint32_t>(VK_IMAGE_LAYOUT_UNDEFINED);
                            const bool has_s_fin = (i < active_rp->attachment_final_stencil_layouts.size() &&
                                                    active_rp->attachment_final_stencil_layouts[i] != UINT32_MAX);
                            const uint32_t final_s_lay =
                                has_s_fin ? active_rp->attachment_final_stencil_layouts[i] : final_lay;
                            if (final_lay != static_cast<uint32_t>(VK_IMAGE_LAYOUT_UNDEFINED)) {
                                st.cb_layouts.set_current_layout(
                                    v->image_id, *pimg, v->aspect_mask,
                                    v->base_mip, v->level_count, v->base_layer, v->layer_count,
                                    final_lay, has_s_fin, final_s_lay);
                            }
                        }
                    }
                }
            }
            st.record_state.in_render_pass = false;
            st.record_state.subpass_uses_secondaries = false;
            st.record_state.active_render_area_known = false;
            st.record_state.active_color_attachment_count_known = false;
            st.record_state.active_rp_id = 0ULL;
            st.record_state.active_fb_id = 0ULL;
            st.record_state.active_rp_compat_sig.reset();
            st.record_state.active_rp_att_view_ids.clear();
            st.record_state.active_rp_subpass_index = 0u;
            st.record_state.active_rp_subpass_count = 0u;
            st.record_state.active_color_attachment_count = 0u;
            st.record_state.active_rp_subpass_samples = 0u;
            return VK_SUCCESS;
        }
        case QIV_VK_OP_vkCmdBeginRendering:
        case QIV_VK_OP_vkCmdBeginRenderingKHR: {
            auto fn = pick_fn(vk->vkCmdBeginRendering, vk->vkCmdBeginRenderingKHR);
            if (fn == nullptr || !svc.dynamic_rendering_enabled) {
                return VK_ERROR_EXTENSION_NOT_PRESENT;
            }
            if (st.cmd_level != VK_COMMAND_BUFFER_LEVEL_PRIMARY || st.record_state.in_render_pass) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            uint32_t flags = 0u;
            vk_wire::WireRect2D area{};
            uint32_t layer_count = 0u;
            uint32_t view_mask = 0u;
            std::vector<vk_wire::WireRenderingAttachment> w_colors;
            uint8_t has_depth = 0u;
            vk_wire::WireRenderingAttachment w_depth{};
            uint8_t has_stencil = 0u;
            vk_wire::WireRenderingAttachment w_stencil{};
            if (!r.read_pod(flags) || !r.read_pod(area) || !r.read_pod(layer_count) ||
                !r.read_pod(view_mask) || !r.read_array(w_colors, 64u) ||
                !r.read_pod(has_depth)) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            if (has_depth != 0u && !r.read_pod(w_depth)) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            if (!r.read_pod(has_stencil)) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            if (has_stencil != 0u && !r.read_pod(w_stencil)) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            constexpr uint32_t kAllowedRenderingFlags =
                VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT |
                VK_RENDERING_SUSPENDING_BIT |
                VK_RENDERING_RESUMING_BIT;
            const uint32_t max_fb_layers =
                (svc.has_device_limits && svc.device_limits.maxFramebufferLayers > 0u)
                    ? svc.device_limits.maxFramebufferLayers
                    : 256u;
            const uint32_t max_color_atts =
                (svc.has_device_limits && svc.device_limits.maxColorAttachments > 0u)
                    ? svc.device_limits.maxColorAttachments
                    : 8u;
            const uint32_t max_fb_w =
                (svc.host_caps.max_framebuffer_width > 0u) ? svc.host_caps.max_framebuffer_width : 16384u;
            const uint32_t max_fb_h =
                (svc.host_caps.max_framebuffer_height > 0u) ? svc.host_caps.max_framebuffer_height : 16384u;
            if ((flags & ~kAllowedRenderingFlags) != 0u ||
                area.x < 0 || area.y < 0 || area.width == 0u || area.height == 0u ||
                area.width > max_fb_w || static_cast<uint32_t>(area.x) > max_fb_w - area.width ||
                area.height > max_fb_h || static_cast<uint32_t>(area.y) > max_fb_h - area.height ||
                w_colors.size() > max_color_atts ||
                layer_count > max_fb_layers ||
                (view_mask == 0u && layer_count == 0u) ||
                (view_mask != 0u && ((svc.host_caps.vk11_feature_bits & kVk11FeatMultiview) == 0ULL ||
                                     (view_mask >> 6u) != 0u))) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            uint32_t required_layers = layer_count;
            if (view_mask != 0u) {
                uint32_t highest_bit = 0u;
                for (uint32_t b = 0u; b < 32u; ++b) {
                    if ((view_mask & (1u << b)) != 0u) {
                        highest_bit = b;
                    }
                }
                required_layers = highest_bit + 1u;
                if (required_layers > max_fb_layers) {
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
            }
            if (has_depth != 0u && has_stencil != 0u) {
                if (w_depth.image_view_id != 0ULL && w_stencil.image_view_id != 0ULL &&
                    w_depth.image_view_id != w_stencil.image_view_id) {
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
                if (w_depth.resolve_image_view_id != 0ULL && w_stencil.resolve_image_view_id != 0ULL &&
                    w_depth.resolve_image_view_id != w_stencil.resolve_image_view_id) {
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
            }
            const bool separate_ds =
                (svc.host_caps.vk12_feature_bits & kVk12FeatSeparateDepthStencilLayouts) != 0ULL;
            uint32_t common_samples = 0u;
            enum class DynAttKind { Color, Depth, Stencil };
            auto convert_att = [&](const vk_wire::WireRenderingAttachment& wa,
                                   DynAttKind kind,
                                   VkRenderingAttachmentInfo& out_att) -> VkResult {
                out_att = VkRenderingAttachmentInfo{};
                out_att.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
                if (!is_valid_image_layout(wa.image_layout) ||
                    !is_valid_image_layout(wa.resolve_image_layout)) {
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
                if (wa.load_op > static_cast<uint32_t>(VK_ATTACHMENT_LOAD_OP_DONT_CARE) ||
                    (wa.store_op != static_cast<uint32_t>(VK_ATTACHMENT_STORE_OP_STORE) &&
                     wa.store_op != static_cast<uint32_t>(VK_ATTACHMENT_STORE_OP_DONT_CARE) &&
                     wa.store_op != static_cast<uint32_t>(VK_ATTACHMENT_STORE_OP_NONE))) {
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
                if (kind == DynAttKind::Color) {
                    if (wa.resolve_mode != static_cast<uint32_t>(VK_RESOLVE_MODE_NONE) &&
                        wa.resolve_mode != static_cast<uint32_t>(VK_RESOLVE_MODE_SAMPLE_ZERO_BIT) &&
                        wa.resolve_mode != static_cast<uint32_t>(VK_RESOLVE_MODE_AVERAGE_BIT)) {
                        return VK_ERROR_INITIALIZATION_FAILED;
                    }
                } else {
                    uint32_t sup_depth_modes = 0u;
                    uint32_t sup_stencil_modes = 0u;
                    bool indep_none = false;
                    bool indep = false;
                    decode_ds_resolve_caps(
                        table.services().host_caps.caps_reserved0,
                        sup_depth_modes,
                        sup_stencil_modes,
                        indep_none,
                        indep);
                    const uint32_t sup_mask =
                        (kind == DynAttKind::Depth) ? sup_depth_modes : sup_stencil_modes;
                    if (wa.resolve_mode != static_cast<uint32_t>(VK_RESOLVE_MODE_NONE) &&
                        (!std::has_single_bit(wa.resolve_mode) ||
                         (wa.resolve_mode & sup_mask) != wa.resolve_mode)) {
                        return VK_ERROR_INITIALIZATION_FAILED;
                    }
                }
                const VulkanResourceTable::ImageViewEntry* att_iv = nullptr;
                const VulkanResourceTable::ImageEntry* att_img = nullptr;
                if (wa.image_view_id != 0ULL) {
                    const VulkanResourceTable::ImageViewEntry* iv = nullptr;
                    if (const VkResult vr = lookup_usable_image_view(table, wa.image_view_id, iv, &st.resources);
                        vr != VK_SUCCESS) {
                        return vr;
                    }
                    const auto* pimg = table.find_image(iv->image_id);
                    const uint32_t lay = sanitize_guest_image_layout(wa.image_layout);
                    if (lay == static_cast<uint32_t>(VK_IMAGE_LAYOUT_UNDEFINED) ||
                        lay == static_cast<uint32_t>(VK_IMAGE_LAYOUT_PREINITIALIZED) ||
                        !iv->identity_swizzle ||
                        iv->level_count != 1u ||
                        iv->layer_count < required_layers ||
                        static_cast<uint32_t>(area.x) > iv->extent.width ||
                        area.width > iv->extent.width - static_cast<uint32_t>(area.x) ||
                        static_cast<uint32_t>(area.y) > iv->extent.height ||
                        area.height > iv->extent.height - static_cast<uint32_t>(area.y)) {
                        return VK_ERROR_INITIALIZATION_FAILED;
                    }
                    const uint32_t iv_eff_usage =
                        (iv->usage != 0u) ? iv->usage : ((pimg != nullptr) ? pimg->usage : 0u);
                    if (kind == DynAttKind::Color) {
                        if ((iv->aspect_mask & VK_IMAGE_ASPECT_COLOR_BIT) == 0u ||
                            (lay != static_cast<uint32_t>(VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL) &&
                             lay != static_cast<uint32_t>(VK_IMAGE_LAYOUT_GENERAL) &&
                             lay != static_cast<uint32_t>(VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL)) ||
                            (pimg != nullptr &&
                             ((iv_eff_usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) == 0u ||
                              is_depth_or_stencil_vk_format(pimg->host_format)))) {
                            return VK_ERROR_INITIALIZATION_FAILED;
                        }
                    } else {
                        const uint32_t need_aspect = (kind == DynAttKind::Depth)
                                                         ? static_cast<uint32_t>(VK_IMAGE_ASPECT_DEPTH_BIT)
                                                         : static_cast<uint32_t>(VK_IMAGE_ASPECT_STENCIL_BIT);
                        if ((iv->aspect_mask & need_aspect) == 0u ||
                            lay == static_cast<uint32_t>(VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL) ||
                            (pimg != nullptr &&
                             ((iv_eff_usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT) == 0u ||
                              !is_depth_or_stencil_vk_format(pimg->host_format) ||
                              !is_layout_compatible_with_format(lay, pimg->host_format, separate_ds)))) {
                            return VK_ERROR_INITIALIZATION_FAILED;
                        }
                    }
                    if (pimg != nullptr) {
                        if (!is_layout_compatible_with_usage(lay, iv_eff_usage)) {
                            return VK_ERROR_INITIALIZATION_FAILED;
                        }
                        if (common_samples == 0u) {
                            common_samples = pimg->samples;
                        } else if (pimg->samples != common_samples) {
                            return VK_ERROR_INITIALIZATION_FAILED;
                        }
                        const uint32_t check_aspect =
                            (kind == DynAttKind::Depth)
                                ? static_cast<uint32_t>(VK_IMAGE_ASPECT_DEPTH_BIT)
                                : ((kind == DynAttKind::Stencil)
                                       ? static_cast<uint32_t>(VK_IMAGE_ASPECT_STENCIL_BIT)
                                       : iv->aspect_mask);
                        if (!st.cb_layouts.expect_layout(
                                iv->image_id, *pimg, check_aspect,
                                iv->base_mip, iv->level_count, iv->base_layer, iv->layer_count, lay)) {
                            return VK_ERROR_INITIALIZATION_FAILED;
                        }
                    }
                    att_iv = iv;
                    att_img = pimg;
                    out_att.imageView = iv->handle;
                    out_att.imageLayout = static_cast<VkImageLayout>(lay);
                    st.mark_swapchain_image(iv->image_id, lay);
                } else {
                    out_att.imageLayout = static_cast<VkImageLayout>(sanitize_guest_image_layout(wa.image_layout));
                }
                out_att.resolveMode = static_cast<VkResolveModeFlagBits>(wa.resolve_mode);
                if (wa.resolve_image_view_id != 0ULL) {
                    if (wa.resolve_mode == static_cast<uint32_t>(VK_RESOLVE_MODE_NONE) ||
                        att_iv == nullptr) {
                        return VK_ERROR_INITIALIZATION_FAILED;
                    }
                    const VulkanResourceTable::ImageViewEntry* riv = nullptr;
                    if (const VkResult vr = lookup_usable_image_view(table, wa.resolve_image_view_id, riv, &st.resources);
                        vr != VK_SUCCESS) {
                        return vr;
                    }
                    const uint32_t rlay = sanitize_guest_image_layout(wa.resolve_image_layout);
                    if (rlay == static_cast<uint32_t>(VK_IMAGE_LAYOUT_UNDEFINED) ||
                        rlay == static_cast<uint32_t>(VK_IMAGE_LAYOUT_PREINITIALIZED) ||
                        !riv->identity_swizzle ||
                        riv->level_count != 1u ||
                        riv->layer_count < required_layers ||
                        riv->format != att_iv->format ||
                        static_cast<uint32_t>(area.x) > riv->extent.width ||
                        area.width > riv->extent.width - static_cast<uint32_t>(area.x) ||
                        static_cast<uint32_t>(area.y) > riv->extent.height ||
                        area.height > riv->extent.height - static_cast<uint32_t>(area.y)) {
                        return VK_ERROR_INITIALIZATION_FAILED;
                    }
                    if (const auto* rpimg = table.find_image(riv->image_id)) {
                        const uint32_t riv_eff_usage = (riv->usage != 0u) ? riv->usage : rpimg->usage;
                        if (!is_layout_compatible_with_usage(rlay, riv_eff_usage) ||
                            rpimg->samples != static_cast<uint32_t>(VK_SAMPLE_COUNT_1_BIT) ||
                            (att_img != nullptr &&
                             att_img->samples == static_cast<uint32_t>(VK_SAMPLE_COUNT_1_BIT))) {
                            return VK_ERROR_INITIALIZATION_FAILED;
                        }
                        if (!st.cb_layouts.expect_layout(
                                riv->image_id, *rpimg, riv->aspect_mask,
                                riv->base_mip, riv->level_count, riv->base_layer, riv->layer_count, rlay)) {
                            return VK_ERROR_INITIALIZATION_FAILED;
                        }
                    }
                    out_att.resolveImageView = riv->handle;
                    out_att.resolveImageLayout = static_cast<VkImageLayout>(rlay);
                    st.mark_swapchain_image(riv->image_id, rlay);
                } else {
                    if (wa.resolve_mode != static_cast<uint32_t>(VK_RESOLVE_MODE_NONE)) {
                        return VK_ERROR_INITIALIZATION_FAILED;
                    }
                    out_att.resolveImageLayout =
                        static_cast<VkImageLayout>(sanitize_guest_image_layout(wa.resolve_image_layout));
                }
                out_att.loadOp = static_cast<VkAttachmentLoadOp>(wa.load_op);
                out_att.storeOp = static_cast<VkAttachmentStoreOp>(wa.store_op);
                out_att.clearValue = to_vk_clear_value(wa.clear_value);
                if ((kind == DynAttKind::Depth || kind == DynAttKind::Stencil) &&
                    wa.load_op == static_cast<uint32_t>(VK_ATTACHMENT_LOAD_OP_CLEAR) &&
                    (!std::isfinite(out_att.clearValue.depthStencil.depth) ||
                     out_att.clearValue.depthStencil.depth < 0.0f ||
                     out_att.clearValue.depthStencil.depth > 1.0f)) {
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
                return VK_SUCCESS;
            };

            std::vector<VkRenderingAttachmentInfo> colors(w_colors.size());
            std::vector<uint32_t> active_color_fmts(w_colors.size(), 0u);
            for (size_t i = 0u; i < w_colors.size(); ++i) {
                const VkResult cr = convert_att(w_colors[i], DynAttKind::Color, colors[i]);
                if (cr != VK_SUCCESS) {
                    return cr;
                }
                if (w_colors[i].image_view_id != 0ULL) {
                    if (const auto* iv = table.find_image_view(w_colors[i].image_view_id)) {
                        active_color_fmts[i] = iv->format;
                    }
                }
            }
            VkRenderingAttachmentInfo depth_att{};
            uint32_t active_depth_fmt = 0u;
            if (has_depth != 0u) {
                const VkResult dr = convert_att(w_depth, DynAttKind::Depth, depth_att);
                if (dr != VK_SUCCESS) {
                    return dr;
                }
                if (w_depth.image_view_id != 0ULL) {
                    if (const auto* iv = table.find_image_view(w_depth.image_view_id)) {
                        active_depth_fmt = iv->format;
                    }
                }
            }
            VkRenderingAttachmentInfo stencil_att{};
            uint32_t active_stencil_fmt = 0u;
            if (has_stencil != 0u) {
                const VkResult sr = convert_att(w_stencil, DynAttKind::Stencil, stencil_att);
                if (sr != VK_SUCCESS) {
                    return sr;
                }
                if (w_stencil.image_view_id != 0ULL) {
                    if (const auto* iv = table.find_image_view(w_stencil.image_view_id)) {
                        active_stencil_fmt = iv->format;
                    }
                }
            }

            const bool resuming = (flags & VK_RENDERING_RESUMING_BIT) != 0u;
            if (st.record_state.rendering_suspended && !resuming) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            if (resuming && !st.record_state.rendering_suspended && st.cmd_index != 0u) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            auto make_att_sig = [](const vk_wire::WireRenderingAttachment& wa,
                                   bool present) -> VulkanResourceTable::DynamicRenderingAttachmentSig {
                VulkanResourceTable::DynamicRenderingAttachmentSig s{};
                s.present = present;
                if (present) {
                    s.image_view_id = wa.image_view_id;
                    s.image_layout = sanitize_guest_image_layout(wa.image_layout);
                    s.resolve_mode = wa.resolve_mode;
                    s.resolve_image_view_id = wa.resolve_image_view_id;
                    s.resolve_image_layout = sanitize_guest_image_layout(wa.resolve_image_layout);
                }
                return s;
            };
            VulkanResourceTable::DynamicRenderingSignature dyn_sig{};
            dyn_sig.area_x = area.x;
            dyn_sig.area_y = area.y;
            dyn_sig.area_w = area.width;
            dyn_sig.area_h = area.height;
            dyn_sig.layer_count = layer_count;
            dyn_sig.view_mask = view_mask;
            dyn_sig.color_atts.reserve(w_colors.size());
            for (const auto& wc : w_colors) {
                dyn_sig.color_atts.push_back(make_att_sig(wc, true));
            }
            dyn_sig.depth_att = make_att_sig(w_depth, has_depth != 0u);
            dyn_sig.stencil_att = make_att_sig(w_stencil, has_stencil != 0u);
            if (st.record_state.rendering_suspended && !(dyn_sig == st.record_state.suspended_rendering_sig)) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }

            VkRenderingInfo ri{};
            ri.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
            ri.flags = static_cast<VkRenderingFlags>(flags);
            ri.renderArea = to_vk_rect2d(area);
            ri.layerCount = layer_count;
            ri.viewMask = view_mask;
            ri.colorAttachmentCount = static_cast<uint32_t>(colors.size());
            ri.pColorAttachments = colors.empty() ? nullptr : colors.data();
            ri.pDepthAttachment = (has_depth != 0u) ? &depth_att : nullptr;
            ri.pStencilAttachment = (has_stencil != 0u) ? &stencil_att : nullptr;
            fn(cmd_buf, &ri);
            if (resuming && !st.record_state.rendering_suspended) {
                st.starts_resuming_rendering = true;
                st.start_resume_sig = dyn_sig;
            }
            st.record_state.rendering_suspended = false;
            st.record_state.in_render_pass = true;
            st.record_state.in_dynamic_rendering = true;
            st.record_state.subpass_uses_secondaries =
                (flags & VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT) != 0u;
            st.record_state.active_render_area_known = true;
            st.record_state.active_color_attachment_count_known = true;
            st.record_state.active_render_area = ri.renderArea;
            st.record_state.active_rp_layers = required_layers;
            st.record_state.active_color_attachment_count = static_cast<uint32_t>(colors.size());
            st.record_state.active_dyn_flags = flags;
            st.record_state.active_dyn_view_mask = view_mask;
            st.record_state.active_dyn_color_formats = std::move(active_color_fmts);
            st.record_state.active_dyn_depth_format = active_depth_fmt;
            st.record_state.active_dyn_stencil_format = active_stencil_fmt;
            st.record_state.active_dyn_samples = common_samples;
            st.record_state.active_dyn_sig = std::move(dyn_sig);
            return VK_SUCCESS;
        }
        case QIV_VK_OP_vkCmdEndRendering:
        case QIV_VK_OP_vkCmdEndRenderingKHR: {
            auto fn = pick_fn(vk->vkCmdEndRendering, vk->vkCmdEndRenderingKHR);
            if (fn == nullptr || !svc.dynamic_rendering_enabled) {
                return VK_ERROR_EXTENSION_NOT_PRESENT;
            }
            if (st.cmd_level != VK_COMMAND_BUFFER_LEVEL_PRIMARY ||
                !st.record_state.in_render_pass || !st.record_state.in_dynamic_rendering ||
                std::any_of(st.active_queries.begin(), st.active_queries.end(),
                            [](const CmdReplayState::ActiveQuery& aq) noexcept { return aq.in_render_pass; })) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            fn(cmd_buf);
            if ((st.record_state.active_dyn_flags & VK_RENDERING_SUSPENDING_BIT) != 0u) {
                st.record_state.rendering_suspended = true;
                st.record_state.suspended_rendering_sig = st.record_state.active_dyn_sig;
            }
            st.record_state.in_render_pass = false;
            st.record_state.in_dynamic_rendering = false;
            st.record_state.subpass_uses_secondaries = false;
            st.record_state.active_render_area_known = false;
            st.record_state.active_color_attachment_count_known = false;
            st.record_state.active_color_attachment_count = 0u;
            st.record_state.active_dyn_flags = 0u;
            st.record_state.active_dyn_view_mask = 0u;
            st.record_state.active_dyn_color_formats.clear();
            st.record_state.active_dyn_depth_format = 0u;
            st.record_state.active_dyn_stencil_format = 0u;
            st.record_state.active_dyn_samples = 0u;
            st.record_state.active_dyn_sig = VulkanResourceTable::DynamicRenderingSignature{};
            return VK_SUCCESS;
        }
        case QIV_VK_OP_vkCmdExecuteCommands: {
            if (st.cmd_level != VK_COMMAND_BUFFER_LEVEL_PRIMARY || !st.active_queries.empty()) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            if (st.record_state.in_render_pass && !st.record_state.subpass_uses_secondaries) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            if (vk->vkCmdExecuteCommands == nullptr) {
                return VK_ERROR_EXTENSION_NOT_PRESENT;
            }
            std::vector<uint64_t> sec_ids;
            if (!r.read_array(sec_ids, 1024u) || sec_ids.empty()) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            const auto* active_rp =
                (st.record_state.in_render_pass && !st.record_state.in_dynamic_rendering &&
                 st.record_state.active_rp_id != 0ULL)
                    ? table.find_render_pass(st.record_state.active_rp_id)
                    : nullptr;
            auto rps_compatible = [](const VulkanResourceTable::RenderPassEntry& a,
                                     const VulkanResourceTable::RenderPassEntry& b) noexcept {
                return a.compat_sig && b.compat_sig && (*a.compat_sig == *b.compat_sig);
            };
            std::vector<VkCommandBuffer> sec_cbs;
            sec_cbs.reserve(sec_ids.size());
            for (uint64_t sid : sec_ids) {
                const auto* scb = table.find_command_buffer(sid);
                if (scb == nullptr || scb->handle == VK_NULL_HANDLE) {
                    return VK_ERROR_UNKNOWN;
                }
                const bool sec_rp_continue =
                    (scb->begin_flags & VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT) != 0u;
                if (scb->level != VK_COMMAND_BUFFER_LEVEL_SECONDARY ||
                    !scb->has_recorded_commands || !scb->valid_executable ||
                    sec_rp_continue != st.record_state.in_render_pass ||
                    !recorded_resources_live(table, scb->resources) ||
                    ((scb->begin_flags & VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT) == 0u &&
                     !st.exclusive_secondary_ids.insert(sid).second)) {
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
                if (st.record_state.in_render_pass) {
                    if (scb->inherited_dynamic_rendering != st.record_state.in_dynamic_rendering) {
                        return VK_ERROR_INITIALIZATION_FAILED;
                    }
                    if (st.record_state.in_dynamic_rendering) {
                        constexpr uint32_t kNonInheritedRenderingFlags =
                            VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT |
                            VK_RENDERING_SUSPENDING_BIT |
                            VK_RENDERING_RESUMING_BIT;
                        if (scb->inherited_dyn_flags !=
                                (st.record_state.active_dyn_flags & ~kNonInheritedRenderingFlags) ||
                            scb->inherited_dyn_view_mask != st.record_state.active_dyn_view_mask ||
                            scb->inherited_dyn_color_formats != st.record_state.active_dyn_color_formats ||
                            scb->inherited_dyn_depth_format != st.record_state.active_dyn_depth_format ||
                            scb->inherited_dyn_stencil_format != st.record_state.active_dyn_stencil_format ||
                            (st.record_state.active_dyn_samples != 0u &&
                             scb->inherited_dyn_samples != st.record_state.active_dyn_samples)) {
                            return VK_ERROR_INITIALIZATION_FAILED;
                        }
                    } else {
                        if (scb->inherited_subpass != st.record_state.active_rp_subpass_index ||
                            (scb->inherited_framebuffer_id != 0ULL &&
                             scb->inherited_framebuffer_id != st.record_state.active_fb_id)) {
                            return VK_ERROR_INITIALIZATION_FAILED;
                        }
                        if (scb->inherited_render_pass_id != st.record_state.active_rp_id) {
                            const auto* sec_rp = table.find_render_pass(scb->inherited_render_pass_id);
                            if (active_rp == nullptr || sec_rp == nullptr ||
                                !rps_compatible(*active_rp, *sec_rp)) {
                                return VK_ERROR_INITIALIZATION_FAILED;
                            }
                        }
                    }
                    if (st.record_state.active_render_area_known) {
                        if (scb->recorded_clears.has_clear_color_attachment &&
                            scb->recorded_clears.max_color_attachment >=
                                st.record_state.active_color_attachment_count) {
                            return VK_ERROR_INITIALIZATION_FAILED;
                        }
                        if (scb->recorded_clears.has_clear_rect) {
                            const VkRect2D& ra = st.record_state.active_render_area;
                            const int64_t ra_x2 =
                                static_cast<int64_t>(ra.offset.x) + static_cast<int64_t>(ra.extent.width);
                            const int64_t ra_y2 =
                                static_cast<int64_t>(ra.offset.y) + static_cast<int64_t>(ra.extent.height);
                            if (scb->recorded_clears.min_x < ra.offset.x ||
                                scb->recorded_clears.min_y < ra.offset.y ||
                                scb->recorded_clears.max_x2 > ra_x2 ||
                                scb->recorded_clears.max_y2 > ra_y2 ||
                                scb->recorded_clears.max_end_layer >
                                    uint64_t{st.record_state.active_rp_layers}) {
                                return VK_ERROR_INITIALIZATION_FAILED;
                            }
                        }
                    }
                }
                if (!st.cb_layouts.check_and_merge_secondary(table, *scb)) {
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
                if (scb->total_draw_vertices > kMaxVerticesPerCmdBuffer - st.total_draw_vertices ||
                    scb->total_dispatch_workgroups >
                        kMaxWorkGroupsPerCmdBuffer - st.total_dispatch_workgroups) {
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
                st.total_draw_vertices += scb->total_draw_vertices;
                st.total_dispatch_workgroups += scb->total_dispatch_workgroups;
                sec_cbs.push_back(scb->handle);
                for (uint64_t img_id : scb->touched_swapchain_image_ids) {
                    st.touched_sc_set.insert(img_id);
                }
                for (const auto& [img_id, lay] : scb->swapchain_exit_layouts) {
                    st.sc_exit_layouts[img_id] = lay;
                }
                st.executed_secondary_cbs.push_back(
                    VulkanResourceTable::SecondaryCbRef{sid, scb->record_epoch});
                for (const auto& ev_op : scb->event_ops) {
                    using Op = VulkanResourceTable::RecordedEventOp::Op;
                    if (ev_op.op == Op::SetV1) {
                        st.cb_event_state[ev_op.event_id] = VulkanResourceTable::EventSignalState{
                            .kind = VulkanResourceTable::EventSignalKind::CmdSetV1,
                            .v1_stage_mask = ev_op.stage_mask,
                            .v2_dep_canonical = {},
                        };
                    } else if (ev_op.op == Op::SetV2) {
                        st.cb_event_state[ev_op.event_id] = VulkanResourceTable::EventSignalState{
                            .kind = VulkanResourceTable::EventSignalKind::CmdSetV2,
                            .v1_stage_mask = 0u,
                            .v2_dep_canonical = ev_op.dep_v2_canonical,
                        };
                    } else if (ev_op.op == Op::Reset) {
                        st.cb_event_state[ev_op.event_id] = VulkanResourceTable::EventSignalState{};
                    }
                    st.event_ops.push_back(ev_op);
                }
                st.query_ops.insert(st.query_ops.end(), scb->query_ops.begin(), scb->query_ops.end());
                st.indirect_ops.insert(st.indirect_ops.end(), scb->indirect_ops.begin(), scb->indirect_ops.end());
            }
            for (uint64_t sid : sec_ids) {
                if (st.exclusive_secondary_ids.contains(sid)) {
                    table.invalidate_primary_cbs_referencing(sid);
                }
            }
            vk->vkCmdExecuteCommands(cmd_buf, static_cast<uint32_t>(sec_cbs.size()), sec_cbs.data());
            st.record_state.after_execute_commands();
            return VK_SUCCESS;
        }

        // Copy / Blit / Resolve / Update / Clear commands
        case QIV_VK_OP_vkCmdCopyBuffer:
        case QIV_VK_OP_vkCmdCopyBuffer2:
        case QIV_VK_OP_vkCmdCopyBuffer2KHR: {
            const bool is_v2 = (opcode != QIV_VK_OP_vkCmdCopyBuffer);
            auto copy2 = pick_fn(vk->vkCmdCopyBuffer2, vk->vkCmdCopyBuffer2KHR);
            if (is_v2 && copy2 == nullptr) {
                return VK_ERROR_EXTENSION_NOT_PRESENT;
            }
            uint64_t src_id = 0ULL, dst_id = 0ULL;
            std::vector<vk_wire::WireBufferCopy> w_regs;
            if (!r.read_pod(src_id) || !r.read_pod(dst_id) ||
                !r.read_array(w_regs, kMaxWireArray) || w_regs.empty()) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            const VulkanResourceTable::BufferEntry* src = nullptr;
            const VulkanResourceTable::BufferEntry* dst = nullptr;
            if (const VkResult sr = lookup_usable_buffer(table, src_id, src, &st.resources); sr != VK_SUCCESS) {
                return sr;
            }
            if (const VkResult dr = lookup_usable_buffer(table, dst_id, dst, &st.resources); dr != VK_SUCCESS) {
                return dr;
            }
            if (st.record_state.in_render_pass ||
                (src->usage & VK_BUFFER_USAGE_TRANSFER_SRC_BIT) == 0u ||
                (dst->usage & VK_BUFFER_USAGE_TRANSFER_DST_BIT) == 0u) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            for (const auto& wc : w_regs) {
                if (!validate_buffer_span(src->size, wc.src_offset, wc.size) ||
                    !validate_buffer_span(dst->size, wc.dst_offset, wc.size)) {
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
            }
            if (buffer_copy_regions_overlap_in_memory(*src, *dst, w_regs)) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            if (is_v2) {
                std::vector<VkBufferCopy2> regs;
                regs.reserve(w_regs.size());
                for (const auto& wc : w_regs) {
                    VkBufferCopy2 c{};
                    c.sType = VK_STRUCTURE_TYPE_BUFFER_COPY_2;
                    c.srcOffset = wc.src_offset;
                    c.dstOffset = wc.dst_offset;
                    c.size = wc.size;
                    regs.push_back(c);
                }
                VkCopyBufferInfo2 ci{VK_STRUCTURE_TYPE_COPY_BUFFER_INFO_2, nullptr,
                                     src->handle, dst->handle,
                                     static_cast<uint32_t>(regs.size()), regs.data()};
                copy2(cmd_buf, &ci);
            } else {
                std::vector<VkBufferCopy> regs;
                regs.reserve(w_regs.size());
                for (const auto& wc : w_regs) {
                    regs.push_back(VkBufferCopy{wc.src_offset, wc.dst_offset, wc.size});
                }
                vk->vkCmdCopyBuffer(cmd_buf, src->handle, dst->handle, static_cast<uint32_t>(regs.size()), regs.data());
            }
            return VK_SUCCESS;
        }
        case QIV_VK_OP_vkCmdCopyImage:
        case QIV_VK_OP_vkCmdCopyImage2:
        case QIV_VK_OP_vkCmdCopyImage2KHR: {
            const bool is_v2 = (opcode != QIV_VK_OP_vkCmdCopyImage);
            auto copy2 = pick_fn(vk->vkCmdCopyImage2, vk->vkCmdCopyImage2KHR);
            if (is_v2 && copy2 == nullptr) {
                return VK_ERROR_EXTENSION_NOT_PRESENT;
            }
            uint64_t src_id = 0ULL, dst_id = 0ULL;
            uint32_t src_lay = 0u, dst_lay = 0u;
            std::vector<vk_wire::WireImageCopy> w_regs;
            if (!r.read_pod(src_id) || !r.read_pod(src_lay) ||
                !r.read_pod(dst_id) || !r.read_pod(dst_lay) ||
                !r.read_array(w_regs, kMaxWireArray) || w_regs.empty()) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            if (!is_valid_image_layout(src_lay) || !is_valid_image_layout(dst_lay)) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            const VulkanResourceTable::ImageEntry* src = nullptr;
            const VulkanResourceTable::ImageEntry* dst = nullptr;
            if (const VkResult sr = lookup_usable_image(table, src_id, src, &st.resources); sr != VK_SUCCESS) {
                return sr;
            }
            if (const VkResult dr = lookup_usable_image(table, dst_id, dst, &st.resources); dr != VK_SUCCESS) {
                return dr;
            }
            if (src->samples != dst->samples ||
                ((is_depth_or_stencil_vk_format(src->host_format) ||
                  is_depth_or_stencil_vk_format(dst->host_format)) &&
                 src->host_format != dst->host_format) ||
                !image_supports_format_feature(svc, *src, VK_FORMAT_FEATURE_TRANSFER_SRC_BIT) ||
                !image_supports_format_feature(svc, *dst, VK_FORMAT_FEATURE_TRANSFER_DST_BIT)) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            for (const auto& wi : w_regs) {
                if (!validate_image_subresource_extent(*src, wi.src_subresource, wi.src_offset, wi.extent) ||
                    !validate_image_subresource_extent(*dst, wi.dst_subresource, wi.dst_offset, wi.extent) ||
                    wi.src_subresource.aspect_mask != wi.dst_subresource.aspect_mask) {
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
                if (src->image_type != static_cast<uint32_t>(VK_IMAGE_TYPE_3D) &&
                    dst->image_type != static_cast<uint32_t>(VK_IMAGE_TYPE_3D) &&
                    wi.src_subresource.layer_count != wi.dst_subresource.layer_count) {
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
                const auto src_blk = resolve_texel_block_layout(src->host_format, wi.src_subresource.aspect_mask);
                const auto dst_blk = resolve_texel_block_layout(dst->host_format, wi.dst_subresource.aspect_mask);
                if (src_blk.bytes == 0u || dst_blk.bytes == 0u || src_blk.bytes != dst_blk.bytes) {
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
            }
            const uint32_t s_lay = sanitize_guest_image_layout(src_lay);
            const uint32_t d_lay = sanitize_guest_image_layout(dst_lay);
            if (st.record_state.in_render_pass ||
                (s_lay != static_cast<uint32_t>(VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL) &&
                 s_lay != static_cast<uint32_t>(VK_IMAGE_LAYOUT_GENERAL)) ||
                (d_lay != static_cast<uint32_t>(VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL) &&
                 d_lay != static_cast<uint32_t>(VK_IMAGE_LAYOUT_GENERAL)) ||
                (src->usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) == 0u ||
                (dst->usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT) == 0u ||
                (src_id != dst_id && memory_bindings_overlap(
                    src->bound_memory_id, src->bound_memory_offset, src->mem_req_size,
                    dst->bound_memory_id, dst->bound_memory_offset, dst->mem_req_size))) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            for (const auto& wi : w_regs) {
                if (!st.cb_layouts.expect_layout(
                        src_id, *src, wi.src_subresource.aspect_mask,
                        wi.src_subresource.mip_level, 1u,
                        wi.src_subresource.base_array_layer, wi.src_subresource.layer_count, s_lay) ||
                    !st.cb_layouts.expect_layout(
                        dst_id, *dst, wi.dst_subresource.aspect_mask,
                        wi.dst_subresource.mip_level, 1u,
                        wi.dst_subresource.base_array_layer, wi.dst_subresource.layer_count, d_lay)) {
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
            }
            st.mark_swapchain_image(src_id, s_lay);
            st.mark_swapchain_image(dst_id, d_lay);
            if (is_v2) {
                std::vector<VkImageCopy2> regs;
                regs.reserve(w_regs.size());
                for (const auto& wi : w_regs) {
                    VkImageCopy2 c{};
                    c.sType = VK_STRUCTURE_TYPE_IMAGE_COPY_2;
                    c.srcSubresource = to_vk_subresource_layers(wi.src_subresource);
                    c.srcOffset = to_vk_offset3d(wi.src_offset);
                    c.dstSubresource = to_vk_subresource_layers(wi.dst_subresource);
                    c.dstOffset = to_vk_offset3d(wi.dst_offset);
                    c.extent = to_vk_extent3d(wi.extent);
                    regs.push_back(c);
                }
                VkCopyImageInfo2 ci{VK_STRUCTURE_TYPE_COPY_IMAGE_INFO_2, nullptr,
                                    src->handle, static_cast<VkImageLayout>(s_lay),
                                    dst->handle, static_cast<VkImageLayout>(d_lay),
                                    static_cast<uint32_t>(regs.size()), regs.data()};
                copy2(cmd_buf, &ci);
            } else {
                std::vector<VkImageCopy> regs;
                regs.reserve(w_regs.size());
                for (const auto& wi : w_regs) {
                    regs.push_back(VkImageCopy{
                        to_vk_subresource_layers(wi.src_subresource),
                        to_vk_offset3d(wi.src_offset),
                        to_vk_subresource_layers(wi.dst_subresource),
                        to_vk_offset3d(wi.dst_offset),
                        to_vk_extent3d(wi.extent),
                    });
                }
                vk->vkCmdCopyImage(
                    cmd_buf,
                    src->handle, static_cast<VkImageLayout>(s_lay),
                    dst->handle, static_cast<VkImageLayout>(d_lay),
                    static_cast<uint32_t>(regs.size()), regs.data());
            }
            return VK_SUCCESS;
        }
        case QIV_VK_OP_vkCmdCopyBufferToImage:
        case QIV_VK_OP_vkCmdCopyBufferToImage2:
        case QIV_VK_OP_vkCmdCopyBufferToImage2KHR: {
            const bool is_v2 = (opcode != QIV_VK_OP_vkCmdCopyBufferToImage);
            if (is_v2 && pick_fn(vk->vkCmdCopyBufferToImage2, vk->vkCmdCopyBufferToImage2KHR) == nullptr) {
                return VK_ERROR_EXTENSION_NOT_PRESENT;
            }
            uint64_t src_buf_id = 0ULL, dst_img_id = 0ULL;
            uint32_t dst_lay = 0u;
            std::vector<vk_wire::WireBufferImageCopy> w_regs;
            if (!r.read_pod(src_buf_id) || !r.read_pod(dst_img_id) || !r.read_pod(dst_lay) ||
                !r.read_array(w_regs, kMaxWireArray) || w_regs.empty()) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            if (!is_valid_image_layout(dst_lay)) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            const VulkanResourceTable::BufferEntry* src_buf = nullptr;
            const VulkanResourceTable::ImageEntry* dst_img = nullptr;
            if (const VkResult br = lookup_usable_buffer(table, src_buf_id, src_buf, &st.resources); br != VK_SUCCESS) {
                return br;
            }
            if (const VkResult ir = lookup_usable_image(table, dst_img_id, dst_img, &st.resources); ir != VK_SUCCESS) {
                return ir;
            }
            for (const auto& wr : w_regs) {
                if (!validate_buffer_image_copy_span(*dst_img, dst_img->guest_format, src_buf->size, wr)) {
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
            }
            const uint32_t d_lay = sanitize_guest_image_layout(dst_lay);
            if (st.record_state.in_render_pass ||
                (d_lay != static_cast<uint32_t>(VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL) &&
                 d_lay != static_cast<uint32_t>(VK_IMAGE_LAYOUT_GENERAL)) ||
                (src_buf->usage & VK_BUFFER_USAGE_TRANSFER_SRC_BIT) == 0u ||
                (dst_img->usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT) == 0u ||
                !image_supports_format_feature(svc, *dst_img, VK_FORMAT_FEATURE_TRANSFER_DST_BIT) ||
                memory_bindings_overlap(
                    src_buf->bound_memory_id, src_buf->bound_memory_offset, src_buf->mem_req_size,
                    dst_img->bound_memory_id, dst_img->bound_memory_offset, dst_img->mem_req_size)) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            for (const auto& wr : w_regs) {
                if (!st.cb_layouts.expect_layout(
                        dst_img_id, *dst_img, wr.image_subresource.aspect_mask,
                        wr.image_subresource.mip_level, 1u,
                        wr.image_subresource.base_array_layer, wr.image_subresource.layer_count, d_lay)) {
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
            }
            st.mark_swapchain_image(dst_img_id, d_lay);

            if (dst_img->is_transcoded) {
#ifdef _WIN32
                const auto* tinfo = table.find_transcoded_image(dst_img_id);
                if (tinfo == nullptr) {
                    return VK_ERROR_FORMAT_NOT_SUPPORTED;
                }
                std::vector<uint8_t> combined_bc;
                std::vector<vk_wire::WireBufferImageCopy> rewritten;
                const VkResult tc_res = build_transcoded_copy_regions(
                    table, *src_buf, *dst_img, *tinfo, w_regs, combined_bc, rewritten);
                if (tc_res != VK_SUCCESS) {
                    return tc_res;
                }
                VkBuffer transient_buf = VK_NULL_HANDLE;
                const VkResult stg_res = create_transient_staging_buffer(
                    svc, table.live_counters(), combined_bc, *st.staging, transient_buf);
                if (stg_res != VK_SUCCESS) {
                    return stg_res;
                }
                return emit_copy_buffer_to_image(
                    vk, cmd_buf, transient_buf, dst_img->handle, d_lay, rewritten, is_v2);
#else
                return VK_ERROR_FORMAT_NOT_SUPPORTED;
#endif
            }
            return emit_copy_buffer_to_image(
                vk, cmd_buf, src_buf->handle, dst_img->handle, d_lay, w_regs, is_v2);
        }
        case QIV_VK_OP_vkCmdCopyImageToBuffer:
        case QIV_VK_OP_vkCmdCopyImageToBuffer2:
        case QIV_VK_OP_vkCmdCopyImageToBuffer2KHR: {
            const bool is_v2 = (opcode != QIV_VK_OP_vkCmdCopyImageToBuffer);
            auto copy2 = pick_fn(vk->vkCmdCopyImageToBuffer2, vk->vkCmdCopyImageToBuffer2KHR);
            if (is_v2 && copy2 == nullptr) {
                return VK_ERROR_EXTENSION_NOT_PRESENT;
            }
            uint64_t src_img_id = 0ULL, dst_buf_id = 0ULL;
            uint32_t src_lay = 0u;
            std::vector<vk_wire::WireBufferImageCopy> w_regs;
            if (!r.read_pod(src_img_id) || !r.read_pod(src_lay) || !r.read_pod(dst_buf_id) ||
                !r.read_array(w_regs, kMaxWireArray) || w_regs.empty()) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            if (!is_valid_image_layout(src_lay)) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            const VulkanResourceTable::ImageEntry* src_img = nullptr;
            const VulkanResourceTable::BufferEntry* dst_buf = nullptr;
            if (const VkResult ir = lookup_usable_image(table, src_img_id, src_img, &st.resources); ir != VK_SUCCESS) {
                return ir;
            }
            if (const VkResult br = lookup_usable_buffer(table, dst_buf_id, dst_buf, &st.resources); br != VK_SUCCESS) {
                return br;
            }
            for (const auto& wr : w_regs) {
                if (!validate_buffer_image_copy_span(*src_img, src_img->host_format, dst_buf->size, wr)) {
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
            }
            const uint32_t s_lay = sanitize_guest_image_layout(src_lay);
            if (st.record_state.in_render_pass ||
                (s_lay != static_cast<uint32_t>(VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL) &&
                 s_lay != static_cast<uint32_t>(VK_IMAGE_LAYOUT_GENERAL)) ||
                (src_img->usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) == 0u ||
                (dst_buf->usage & VK_BUFFER_USAGE_TRANSFER_DST_BIT) == 0u ||
                !image_supports_format_feature(svc, *src_img, VK_FORMAT_FEATURE_TRANSFER_SRC_BIT) ||
                memory_bindings_overlap(
                    src_img->bound_memory_id, src_img->bound_memory_offset, src_img->mem_req_size,
                    dst_buf->bound_memory_id, dst_buf->bound_memory_offset, dst_buf->mem_req_size)) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            for (const auto& wr : w_regs) {
                if (!st.cb_layouts.expect_layout(
                        src_img_id, *src_img, wr.image_subresource.aspect_mask,
                        wr.image_subresource.mip_level, 1u,
                        wr.image_subresource.base_array_layer, wr.image_subresource.layer_count, s_lay)) {
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
            }
            st.mark_swapchain_image(src_img_id, s_lay);
            if (is_v2) {
                std::vector<VkBufferImageCopy2> regs;
                regs.reserve(w_regs.size());
                for (const auto& wr : w_regs) {
                    VkBufferImageCopy2 reg{};
                    reg.sType = VK_STRUCTURE_TYPE_BUFFER_IMAGE_COPY_2;
                    reg.bufferOffset = wr.buffer_offset;
                    reg.bufferRowLength = wr.buffer_row_length;
                    reg.bufferImageHeight = wr.buffer_image_height;
                    reg.imageSubresource = to_vk_subresource_layers(wr.image_subresource);
                    reg.imageOffset = to_vk_offset3d(wr.image_offset);
                    reg.imageExtent = to_vk_extent3d(wr.image_extent);
                    regs.push_back(reg);
                }
                VkCopyImageToBufferInfo2 info{VK_STRUCTURE_TYPE_COPY_IMAGE_TO_BUFFER_INFO_2, nullptr,
                                              src_img->handle, static_cast<VkImageLayout>(s_lay),
                                              dst_buf->handle,
                                              static_cast<uint32_t>(regs.size()), regs.data()};
                copy2(cmd_buf, &info);
            } else {
                std::vector<VkBufferImageCopy> regs;
                regs.reserve(w_regs.size());
                for (const auto& wr : w_regs) {
                    regs.push_back(VkBufferImageCopy{
                        wr.buffer_offset, wr.buffer_row_length, wr.buffer_image_height,
                        to_vk_subresource_layers(wr.image_subresource),
                        to_vk_offset3d(wr.image_offset),
                        to_vk_extent3d(wr.image_extent),
                    });
                }
                vk->vkCmdCopyImageToBuffer(
                    cmd_buf, src_img->handle, static_cast<VkImageLayout>(s_lay),
                    dst_buf->handle, static_cast<uint32_t>(regs.size()), regs.data());
            }
            return VK_SUCCESS;
        }
        case QIV_VK_OP_vkCmdBlitImage:
        case QIV_VK_OP_vkCmdBlitImage2:
        case QIV_VK_OP_vkCmdBlitImage2KHR: {
            const bool is_v2 = (opcode != QIV_VK_OP_vkCmdBlitImage);
            auto blit2 = pick_fn(vk->vkCmdBlitImage2, vk->vkCmdBlitImage2KHR);
            if (is_v2 && blit2 == nullptr) {
                return VK_ERROR_EXTENSION_NOT_PRESENT;
            }
            uint64_t src_id = 0ULL, dst_id = 0ULL;
            uint32_t src_lay = 0u, dst_lay = 0u, filter = 0u;
            std::vector<vk_wire::WireImageBlit> w_blits;
            if (!r.read_pod(src_id) || !r.read_pod(src_lay) ||
                !r.read_pod(dst_id) || !r.read_pod(dst_lay) ||
                !r.read_array(w_blits, kMaxWireArray) || !r.read_pod(filter) ||
                w_blits.empty()) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            if (!is_valid_image_layout(src_lay) || !is_valid_image_layout(dst_lay) ||
                (filter != static_cast<uint32_t>(VK_FILTER_NEAREST) &&
                 filter != static_cast<uint32_t>(VK_FILTER_LINEAR))) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            const VulkanResourceTable::ImageEntry* src = nullptr;
            const VulkanResourceTable::ImageEntry* dst = nullptr;
            if (const VkResult sr = lookup_usable_image(table, src_id, src, &st.resources); sr != VK_SUCCESS) {
                return sr;
            }
            if (const VkResult dr = lookup_usable_image(table, dst_id, dst, &st.resources); dr != VK_SUCCESS) {
                return dr;
            }
            const uint32_t src_cls = blit_format_numeric_class(src->host_format);
            const uint32_t dst_cls = blit_format_numeric_class(dst->host_format);
            if (src_cls != dst_cls ||
                (src_cls == 3u &&
                 (src->host_format != dst->host_format ||
                  filter != static_cast<uint32_t>(VK_FILTER_NEAREST))) ||
                (filter == static_cast<uint32_t>(VK_FILTER_LINEAR) && (src_cls == 1u || src_cls == 2u))) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            const VkFormatFeatureFlags src_req_feats =
                VK_FORMAT_FEATURE_BLIT_SRC_BIT |
                ((filter == static_cast<uint32_t>(VK_FILTER_LINEAR))
                     ? VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT
                     : VkFormatFeatureFlags{0u});
            if (!image_supports_format_feature(svc, *src, src_req_feats) ||
                !image_supports_format_feature(svc, *dst, VK_FORMAT_FEATURE_BLIT_DST_BIT)) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            for (const auto& wb : w_blits) {
                if (!validate_image_blit_bounds(*src, wb.src_subresource, wb.src_offsets) ||
                    !validate_image_blit_bounds(*dst, wb.dst_subresource, wb.dst_offsets) ||
                    wb.src_subresource.aspect_mask != wb.dst_subresource.aspect_mask ||
                    wb.src_subresource.layer_count != wb.dst_subresource.layer_count) {
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
            }
            const uint32_t s_lay = sanitize_guest_image_layout(src_lay);
            const uint32_t d_lay = sanitize_guest_image_layout(dst_lay);
            if (st.record_state.in_render_pass ||
                (s_lay != static_cast<uint32_t>(VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL) &&
                 s_lay != static_cast<uint32_t>(VK_IMAGE_LAYOUT_GENERAL)) ||
                (d_lay != static_cast<uint32_t>(VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL) &&
                 d_lay != static_cast<uint32_t>(VK_IMAGE_LAYOUT_GENERAL)) ||
                (src->usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) == 0u ||
                (dst->usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT) == 0u ||
                (src_id != dst_id && memory_bindings_overlap(
                    src->bound_memory_id, src->bound_memory_offset, src->mem_req_size,
                    dst->bound_memory_id, dst->bound_memory_offset, dst->mem_req_size))) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            for (const auto& wi : w_blits) {
                if (!st.cb_layouts.expect_layout(
                        src_id, *src, wi.src_subresource.aspect_mask,
                        wi.src_subresource.mip_level, 1u,
                        wi.src_subresource.base_array_layer, wi.src_subresource.layer_count, s_lay) ||
                    !st.cb_layouts.expect_layout(
                        dst_id, *dst, wi.dst_subresource.aspect_mask,
                        wi.dst_subresource.mip_level, 1u,
                        wi.dst_subresource.base_array_layer, wi.dst_subresource.layer_count, d_lay)) {
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
            }
            st.mark_swapchain_image(src_id, s_lay);
            st.mark_swapchain_image(dst_id, d_lay);
            if (is_v2) {
                std::vector<VkImageBlit2> regs;
                regs.reserve(w_blits.size());
                for (const auto& wb : w_blits) {
                    VkImageBlit2 b{};
                    b.sType = VK_STRUCTURE_TYPE_IMAGE_BLIT_2;
                    b.srcSubresource = to_vk_subresource_layers(wb.src_subresource);
                    b.srcOffsets[0] = to_vk_offset3d(wb.src_offsets[0]);
                    b.srcOffsets[1] = to_vk_offset3d(wb.src_offsets[1]);
                    b.dstSubresource = to_vk_subresource_layers(wb.dst_subresource);
                    b.dstOffsets[0] = to_vk_offset3d(wb.dst_offsets[0]);
                    b.dstOffsets[1] = to_vk_offset3d(wb.dst_offsets[1]);
                    regs.push_back(b);
                }
                VkBlitImageInfo2 bi{VK_STRUCTURE_TYPE_BLIT_IMAGE_INFO_2, nullptr,
                                    src->handle, static_cast<VkImageLayout>(s_lay),
                                    dst->handle, static_cast<VkImageLayout>(d_lay),
                                    static_cast<uint32_t>(regs.size()), regs.data(),
                                    static_cast<VkFilter>(filter)};
                blit2(cmd_buf, &bi);
            } else {
                std::vector<VkImageBlit> regs;
                regs.reserve(w_blits.size());
                for (const auto& wb : w_blits) {
                    regs.push_back(VkImageBlit{
                        to_vk_subresource_layers(wb.src_subresource),
                        {to_vk_offset3d(wb.src_offsets[0]), to_vk_offset3d(wb.src_offsets[1])},
                        to_vk_subresource_layers(wb.dst_subresource),
                        {to_vk_offset3d(wb.dst_offsets[0]), to_vk_offset3d(wb.dst_offsets[1])},
                    });
                }
                vk->vkCmdBlitImage(
                    cmd_buf,
                    src->handle, static_cast<VkImageLayout>(s_lay),
                    dst->handle, static_cast<VkImageLayout>(d_lay),
                    static_cast<uint32_t>(regs.size()), regs.data(),
                    static_cast<VkFilter>(filter));
            }
            return VK_SUCCESS;
        }
        case QIV_VK_OP_vkCmdResolveImage:
        case QIV_VK_OP_vkCmdResolveImage2:
        case QIV_VK_OP_vkCmdResolveImage2KHR: {
            const bool is_v2 = (opcode != QIV_VK_OP_vkCmdResolveImage);
            auto res2 = pick_fn(vk->vkCmdResolveImage2, vk->vkCmdResolveImage2KHR);
            if (is_v2 && res2 == nullptr) {
                return VK_ERROR_EXTENSION_NOT_PRESENT;
            }
            uint64_t src_id = 0ULL, dst_id = 0ULL;
            uint32_t src_lay = 0u, dst_lay = 0u;
            std::vector<vk_wire::WireImageResolve> w_regs;
            if (!r.read_pod(src_id) || !r.read_pod(src_lay) ||
                !r.read_pod(dst_id) || !r.read_pod(dst_lay) ||
                !r.read_array(w_regs, kMaxWireArray) || w_regs.empty()) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            if (!is_valid_image_layout(src_lay) || !is_valid_image_layout(dst_lay)) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            const VulkanResourceTable::ImageEntry* src = nullptr;
            const VulkanResourceTable::ImageEntry* dst = nullptr;
            if (const VkResult sr = lookup_usable_image(table, src_id, src, &st.resources); sr != VK_SUCCESS) {
                return sr;
            }
            if (const VkResult dr = lookup_usable_image(table, dst_id, dst, &st.resources); dr != VK_SUCCESS) {
                return dr;
            }
            if (src->samples == static_cast<uint32_t>(VK_SAMPLE_COUNT_1_BIT) ||
                dst->samples != static_cast<uint32_t>(VK_SAMPLE_COUNT_1_BIT) ||
                src->host_format != dst->host_format ||
                is_depth_or_stencil_vk_format(src->host_format) ||
                is_compressed_vk_format(src->host_format) ||
                !image_supports_format_feature(svc, *dst, VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            for (const auto& wr : w_regs) {
                if (!validate_image_subresource_extent(*src, wr.src_subresource, wr.src_offset, wr.extent) ||
                    !validate_image_subresource_extent(*dst, wr.dst_subresource, wr.dst_offset, wr.extent) ||
                    wr.src_subresource.aspect_mask != static_cast<uint32_t>(VK_IMAGE_ASPECT_COLOR_BIT) ||
                    wr.dst_subresource.aspect_mask != static_cast<uint32_t>(VK_IMAGE_ASPECT_COLOR_BIT) ||
                    wr.src_subresource.layer_count != wr.dst_subresource.layer_count) {
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
            }
            const uint32_t s_lay = sanitize_guest_image_layout(src_lay);
            const uint32_t d_lay = sanitize_guest_image_layout(dst_lay);
            if (st.record_state.in_render_pass ||
                (s_lay != static_cast<uint32_t>(VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL) &&
                 s_lay != static_cast<uint32_t>(VK_IMAGE_LAYOUT_GENERAL)) ||
                (d_lay != static_cast<uint32_t>(VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL) &&
                 d_lay != static_cast<uint32_t>(VK_IMAGE_LAYOUT_GENERAL)) ||
                (src->usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) == 0u ||
                (dst->usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT) == 0u ||
                (src_id != dst_id && memory_bindings_overlap(
                    src->bound_memory_id, src->bound_memory_offset, src->mem_req_size,
                    dst->bound_memory_id, dst->bound_memory_offset, dst->mem_req_size))) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            for (const auto& wi : w_regs) {
                if (!st.cb_layouts.expect_layout(
                        src_id, *src, wi.src_subresource.aspect_mask,
                        wi.src_subresource.mip_level, 1u,
                        wi.src_subresource.base_array_layer, wi.src_subresource.layer_count, s_lay) ||
                    !st.cb_layouts.expect_layout(
                        dst_id, *dst, wi.dst_subresource.aspect_mask,
                        wi.dst_subresource.mip_level, 1u,
                        wi.dst_subresource.base_array_layer, wi.dst_subresource.layer_count, d_lay)) {
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
            }
            st.mark_swapchain_image(src_id, s_lay);
            st.mark_swapchain_image(dst_id, d_lay);
            if (is_v2) {
                std::vector<VkImageResolve2> regs;
                regs.reserve(w_regs.size());
                for (const auto& wr : w_regs) {
                    VkImageResolve2 reg{};
                    reg.sType = VK_STRUCTURE_TYPE_IMAGE_RESOLVE_2;
                    reg.srcSubresource = to_vk_subresource_layers(wr.src_subresource);
                    reg.srcOffset = to_vk_offset3d(wr.src_offset);
                    reg.dstSubresource = to_vk_subresource_layers(wr.dst_subresource);
                    reg.dstOffset = to_vk_offset3d(wr.dst_offset);
                    reg.extent = to_vk_extent3d(wr.extent);
                    regs.push_back(reg);
                }
                VkResolveImageInfo2 ri{VK_STRUCTURE_TYPE_RESOLVE_IMAGE_INFO_2, nullptr,
                                       src->handle, static_cast<VkImageLayout>(s_lay),
                                       dst->handle, static_cast<VkImageLayout>(d_lay),
                                       static_cast<uint32_t>(regs.size()), regs.data()};
                res2(cmd_buf, &ri);
            } else {
                std::vector<VkImageResolve> regs;
                regs.reserve(w_regs.size());
                for (const auto& wr : w_regs) {
                    regs.push_back(VkImageResolve{
                        to_vk_subresource_layers(wr.src_subresource),
                        to_vk_offset3d(wr.src_offset),
                        to_vk_subresource_layers(wr.dst_subresource),
                        to_vk_offset3d(wr.dst_offset),
                        to_vk_extent3d(wr.extent),
                    });
                }
                vk->vkCmdResolveImage(
                    cmd_buf,
                    src->handle, static_cast<VkImageLayout>(s_lay),
                    dst->handle, static_cast<VkImageLayout>(d_lay),
                    static_cast<uint32_t>(regs.size()), regs.data());
            }
            return VK_SUCCESS;
        }
        case QIV_VK_OP_vkCmdUpdateBuffer: {
            uint64_t dst_id = 0ULL;
            uint64_t dst_off = 0ULL;
            std::span<const uint8_t> data;
            if (!r.read_pod(dst_id) || !r.read_pod(dst_off) || !r.read_bytes(data, 65536u)) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            const VulkanResourceTable::BufferEntry* buf = nullptr;
            if (const VkResult br = lookup_usable_buffer(table, dst_id, buf, &st.resources); br != VK_SUCCESS) {
                return br;
            }
            if (st.record_state.in_render_pass ||
                (buf->usage & VK_BUFFER_USAGE_TRANSFER_DST_BIT) == 0u ||
                data.size() > 65536u ||
                !validate_buffer_span(buf->size, dst_off, static_cast<uint64_t>(data.size()), false, 4ULL)) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            vk->vkCmdUpdateBuffer(cmd_buf, buf->handle, dst_off, data.size(), data.data());
            return VK_SUCCESS;
        }
        case QIV_VK_OP_vkCmdClearColorImage: {
            uint64_t img_id = 0ULL;
            uint32_t lay = 0u;
            vk_wire::WireClearValue w_cv{};
            std::vector<vk_wire::WireImageSubresourceRange> w_ranges;
            if (!r.read_pod(img_id) || !r.read_pod(lay) || !r.read_pod(w_cv) ||
                !r.read_array(w_ranges, 256u) || w_ranges.empty()) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            if (!is_valid_image_layout(lay)) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            const VulkanResourceTable::ImageEntry* img = nullptr;
            if (const VkResult ir = lookup_usable_image(table, img_id, img, &st.resources); ir != VK_SUCCESS) {
                return ir;
            }
            for (const auto& wr : w_ranges) {
                if (wr.aspect_mask != static_cast<uint32_t>(VK_IMAGE_ASPECT_COLOR_BIT) ||
                    !validate_image_subresource_range(*img, wr)) {
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
            }
            const uint32_t clean_lay = sanitize_guest_image_layout(lay);
            if (st.record_state.in_render_pass ||
                (clean_lay != static_cast<uint32_t>(VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL) &&
                 clean_lay != static_cast<uint32_t>(VK_IMAGE_LAYOUT_GENERAL)) ||
                (img->usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT) == 0u ||
                !image_supports_format_feature(svc, *img, VK_FORMAT_FEATURE_TRANSFER_DST_BIT) ||
                is_depth_or_stencil_vk_format(img->host_format) ||
                is_compressed_vk_format(img->host_format) ||
                is_64bit_gt2_comp_vk_format(img->host_format)) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            for (const auto& wr : w_ranges) {
                if (!st.cb_layouts.expect_layout(
                        img_id, *img, wr.aspect_mask,
                        wr.base_mip_level, wr.level_count,
                        wr.base_array_layer, wr.layer_count, clean_lay)) {
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
            }
            st.mark_swapchain_image(img_id, clean_lay);
            const VkClearValue cv = to_vk_clear_value(w_cv);
            std::vector<VkImageSubresourceRange> ranges;
            ranges.reserve(w_ranges.size());
            for (const auto& wr : w_ranges) {
                ranges.push_back(to_vk_subresource_range(wr));
            }
            vk->vkCmdClearColorImage(
                cmd_buf, img->handle, static_cast<VkImageLayout>(clean_lay),
                &cv.color, static_cast<uint32_t>(ranges.size()), ranges.data());
            return VK_SUCCESS;
        }
        case QIV_VK_OP_vkCmdClearDepthStencilImage: {
            uint64_t img_id = 0ULL;
            uint32_t lay = 0u;
            float depth = 0.0f;
            uint32_t stencil = 0u;
            std::vector<vk_wire::WireImageSubresourceRange> w_ranges;
            if (!r.read_pod(img_id) || !r.read_pod(lay) || !r.read_pod(depth) ||
                !r.read_pod(stencil) || !r.read_array(w_ranges, 256u) || w_ranges.empty()) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            if (!is_valid_image_layout(lay)) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            const VulkanResourceTable::ImageEntry* img = nullptr;
            if (const VkResult ir = lookup_usable_image(table, img_id, img, &st.resources); ir != VK_SUCCESS) {
                return ir;
            }
            if (!std::isfinite(depth) || depth < 0.0f || depth > 1.0f) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            for (const auto& wr : w_ranges) {
                if (!validate_image_subresource_range(*img, wr)) {
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
                constexpr uint32_t kDsMask = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
                if (wr.aspect_mask == 0u || (wr.aspect_mask & ~kDsMask) != 0u) {
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
                if (is_depth_only_vk_format(img->host_format) &&
                    wr.aspect_mask != static_cast<uint32_t>(VK_IMAGE_ASPECT_DEPTH_BIT)) {
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
                if (is_stencil_only_vk_format(img->host_format) &&
                    wr.aspect_mask != static_cast<uint32_t>(VK_IMAGE_ASPECT_STENCIL_BIT)) {
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
            }
            const uint32_t clean_lay = sanitize_guest_image_layout(lay);
            if (st.record_state.in_render_pass ||
                (clean_lay != static_cast<uint32_t>(VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL) &&
                 clean_lay != static_cast<uint32_t>(VK_IMAGE_LAYOUT_GENERAL)) ||
                (img->usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT) == 0u ||
                !image_supports_format_feature(svc, *img, VK_FORMAT_FEATURE_TRANSFER_DST_BIT) ||
                !is_depth_or_stencil_vk_format(img->host_format)) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            for (const auto& wr : w_ranges) {
                if (!st.cb_layouts.expect_layout(
                        img_id, *img, wr.aspect_mask,
                        wr.base_mip_level, wr.level_count,
                        wr.base_array_layer, wr.layer_count, clean_lay)) {
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
            }
            const VkClearDepthStencilValue dsv{depth, stencil};
            std::vector<VkImageSubresourceRange> ranges;
            ranges.reserve(w_ranges.size());
            for (const auto& wr : w_ranges) {
                ranges.push_back(to_vk_subresource_range(wr));
            }
            vk->vkCmdClearDepthStencilImage(
                cmd_buf, img->handle, static_cast<VkImageLayout>(clean_lay),
                &dsv, static_cast<uint32_t>(ranges.size()), ranges.data());
            return VK_SUCCESS;
        }
        case QIV_VK_OP_vkCmdClearAttachments: {
            std::vector<vk_wire::WireClearAttachment> w_atts;
            std::vector<vk_wire::WireClearRect> w_rects;
            if (!r.read_array(w_atts, 256u) || !r.read_array(w_rects, 256u) ||
                w_atts.empty() || w_rects.empty() ||
                !st.record_state.in_render_pass || st.record_state.subpass_uses_secondaries) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            constexpr uint32_t kAllClearAspects =
                VK_IMAGE_ASPECT_COLOR_BIT | VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
            std::vector<VkClearAttachment> atts;
            atts.reserve(w_atts.size());
            for (const auto& wa : w_atts) {
                if (wa.aspect_mask == 0u || (wa.aspect_mask & ~kAllClearAspects) != 0u) {
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
                const bool has_color = (wa.aspect_mask & VK_IMAGE_ASPECT_COLOR_BIT) != 0u;
                const bool has_depth = (wa.aspect_mask & VK_IMAGE_ASPECT_DEPTH_BIT) != 0u;
                const bool has_stencil = (wa.aspect_mask & VK_IMAGE_ASPECT_STENCIL_BIT) != 0u;
                if (has_color && (has_depth || has_stencil)) {
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
                if (has_color && st.record_state.active_color_attachment_count_known &&
                    wa.color_attachment >= st.record_state.active_color_attachment_count) {
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
                const VkClearValue cv = to_vk_clear_value(wa.clear_value);
                if ((has_depth || has_stencil) &&
                    (!std::isfinite(cv.depthStencil.depth) ||
                     cv.depthStencil.depth < 0.0f || cv.depthStencil.depth > 1.0f)) {
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
                atts.push_back(VkClearAttachment{
                    static_cast<VkImageAspectFlags>(wa.aspect_mask),
                    wa.color_attachment,
                    cv,
                });
            }
            std::vector<VkClearRect> rects;
            rects.reserve(w_rects.size());
            const VkRect2D& ra = st.record_state.active_render_area;
            for (const auto& wr : w_rects) {
                if (wr.rect.x < 0 || wr.rect.y < 0 ||
                    wr.rect.width == 0u || wr.rect.height == 0u ||
                    wr.layer_count == 0u) {
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
                const int64_t rx2 = static_cast<int64_t>(wr.rect.x) + static_cast<int64_t>(wr.rect.width);
                const int64_t ry2 = static_cast<int64_t>(wr.rect.y) + static_cast<int64_t>(wr.rect.height);
                const uint64_t end_layer = uint64_t{wr.base_array_layer} + uint64_t{wr.layer_count};
                if (rx2 > std::numeric_limits<int32_t>::max() ||
                    ry2 > std::numeric_limits<int32_t>::max() ||
                    end_layer > std::numeric_limits<uint32_t>::max()) {
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
                if (st.record_state.active_render_area_known) {
                    const int64_t ra_x2 =
                        static_cast<int64_t>(ra.offset.x) + static_cast<int64_t>(ra.extent.width);
                    const int64_t ra_y2 =
                        static_cast<int64_t>(ra.offset.y) + static_cast<int64_t>(ra.extent.height);
                    if (wr.rect.x < ra.offset.x || wr.rect.y < ra.offset.y ||
                        rx2 > ra_x2 || ry2 > ra_y2 ||
                        end_layer > uint64_t{st.record_state.active_rp_layers}) {
                        return VK_ERROR_INITIALIZATION_FAILED;
                    }
                }
                rects.push_back(VkClearRect{to_vk_rect2d(wr.rect), wr.base_array_layer, wr.layer_count});
            }
            for (const auto& wa : w_atts) {
                if ((wa.aspect_mask & VK_IMAGE_ASPECT_COLOR_BIT) != 0u) {
                    st.recorded_clears.note_color_attachment(wa.color_attachment);
                }
            }
            for (const auto& wr : w_rects) {
                const int64_t rx2 = static_cast<int64_t>(wr.rect.x) + static_cast<int64_t>(wr.rect.width);
                const int64_t ry2 = static_cast<int64_t>(wr.rect.y) + static_cast<int64_t>(wr.rect.height);
                const uint64_t end_layer = uint64_t{wr.base_array_layer} + uint64_t{wr.layer_count};
                st.recorded_clears.note_clear_rect(wr.rect.x, wr.rect.y, rx2, ry2, end_layer);
            }
            vk->vkCmdClearAttachments(
                cmd_buf,
                static_cast<uint32_t>(atts.size()), atts.data(),
                static_cast<uint32_t>(rects.size()), rects.data());
            return VK_SUCCESS;
        }

        // Barriers, events & synchronization2, timestamps2, query copy
        case QIV_VK_OP_vkCmdPipelineBarrier: {
            uint32_t src_stage = 0u, dst_stage = 0u, dep_flags = 0u;
            if (!r.read_pod(src_stage) || !r.read_pod(dst_stage) || !r.read_pod(dep_flags) ||
                st.record_state.in_dynamic_rendering ||
                !validate_dep_flags(dep_flags, st.record_state.in_render_pass)) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            std::vector<VkMemoryBarrier> mems;
            std::vector<VkBufferMemoryBarrier> bufs;
            std::vector<VkImageMemoryBarrier> imgs;
            const VkResult br = read_dependency_v1_arrays(
                table, r, src_stage, dst_stage, st.resources,
                st.touched_sc_set, st.sc_exit_layouts, st.cb_layouts, mems, bufs, imgs);
            if (br != VK_SUCCESS) {
                return br;
            }
            if (st.record_state.in_render_pass) {
                if (!bufs.empty()) {
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
                uint64_t cmd_src_access = 0ULL;
                uint64_t cmd_dst_access = 0ULL;
                for (const auto& mb : mems) {
                    cmd_src_access |= mb.srcAccessMask;
                    cmd_dst_access |= mb.dstAccessMask;
                }
                for (const auto& ib : imgs) {
                    if (ib.oldLayout != ib.newLayout ||
                        ib.srcQueueFamilyIndex != ib.dstQueueFamilyIndex) {
                        return VK_ERROR_INITIALIZATION_FAILED;
                    }
                    if (!st.record_state.active_rp_att_view_ids.empty()) {
                        bool is_rp_att = false;
                        for (uint64_t vid : st.record_state.active_rp_att_view_ids) {
                            if (const auto* iv = table.find_image_view(vid)) {
                                if (const auto* pimg = table.find_image(iv->image_id);
                                    pimg != nullptr && pimg->handle == ib.image) {
                                    is_rp_att = true;
                                    break;
                                }
                            }
                        }
                        if (!is_rp_att) {
                            return VK_ERROR_INITIALIZATION_FAILED;
                        }
                    }
                    cmd_src_access |= ib.srcAccessMask;
                    cmd_dst_access |= ib.dstAccessMask;
                }
                if (!validate_render_pass_self_dep(
                        st.record_state.active_rp_compat_sig.get(),
                        st.record_state.active_rp_subpass_index,
                        dep_flags,
                        src_stage,
                        dst_stage,
                        cmd_src_access,
                        cmd_dst_access)) {
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
            }
            vk->vkCmdPipelineBarrier(
                cmd_buf,
                static_cast<VkPipelineStageFlags>(src_stage),
                static_cast<VkPipelineStageFlags>(dst_stage),
                static_cast<VkDependencyFlags>(dep_flags),
                static_cast<uint32_t>(mems.size()), mems.empty() ? nullptr : mems.data(),
                static_cast<uint32_t>(bufs.size()), bufs.empty() ? nullptr : bufs.data(),
                static_cast<uint32_t>(imgs.size()), imgs.empty() ? nullptr : imgs.data());
            return VK_SUCCESS;
        }
        case QIV_VK_OP_vkCmdPipelineBarrier2:
        case QIV_VK_OP_vkCmdPipelineBarrier2KHR: {
            auto fn = pick_fn(vk->vkCmdPipelineBarrier2, vk->vkCmdPipelineBarrier2KHR);
            if (fn == nullptr) {
                return VK_ERROR_EXTENSION_NOT_PRESENT;
            }
            if (st.record_state.in_dynamic_rendering) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            DependencyV2Storage dep{};
            const VkResult dr = read_dependency_v2(
                table, r, st.record_state.in_render_pass, st.resources,
                st.touched_sc_set, st.sc_exit_layouts, st.cb_layouts, dep);
            if (dr != VK_SUCCESS) {
                return dr;
            }
            if (st.record_state.in_render_pass) {
                if (!dep.bufs.empty()) {
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
                uint64_t cmd_src_stage = 0ULL;
                uint64_t cmd_dst_stage = 0ULL;
                uint64_t cmd_src_access = 0ULL;
                uint64_t cmd_dst_access = 0ULL;
                for (const auto& mb : dep.mems) {
                    cmd_src_stage |= mb.srcStageMask;
                    cmd_dst_stage |= mb.dstStageMask;
                    cmd_src_access |= mb.srcAccessMask;
                    cmd_dst_access |= mb.dstAccessMask;
                }
                for (const auto& ib : dep.imgs) {
                    if (ib.oldLayout != ib.newLayout ||
                        ib.srcQueueFamilyIndex != ib.dstQueueFamilyIndex) {
                        return VK_ERROR_INITIALIZATION_FAILED;
                    }
                    if (!st.record_state.active_rp_att_view_ids.empty()) {
                        bool is_rp_att = false;
                        for (uint64_t vid : st.record_state.active_rp_att_view_ids) {
                            if (const auto* iv = table.find_image_view(vid)) {
                                if (const auto* pimg = table.find_image(iv->image_id);
                                    pimg != nullptr && pimg->handle == ib.image) {
                                    is_rp_att = true;
                                    break;
                                }
                            }
                        }
                        if (!is_rp_att) {
                            return VK_ERROR_INITIALIZATION_FAILED;
                        }
                    }
                    cmd_src_stage |= ib.srcStageMask;
                    cmd_dst_stage |= ib.dstStageMask;
                    cmd_src_access |= ib.srcAccessMask;
                    cmd_dst_access |= ib.dstAccessMask;
                }
                if (!validate_render_pass_self_dep(
                        st.record_state.active_rp_compat_sig.get(),
                        st.record_state.active_rp_subpass_index,
                        static_cast<uint32_t>(dep.dep.dependencyFlags),
                        cmd_src_stage,
                        cmd_dst_stage,
                        cmd_src_access,
                        cmd_dst_access)) {
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
            }
            fn(cmd_buf, &dep.dep);
            return VK_SUCCESS;
        }
        case QIV_VK_OP_vkCmdSetEvent:
        case QIV_VK_OP_vkCmdResetEvent: {
            uint64_t ev_id = 0ULL;
            uint32_t stage_mask = 0u;
            if (!r.read_pod(ev_id) || !r.read_pod(stage_mask) ||
                st.record_state.in_render_pass ||
                !validate_stage_access_v1(stage_mask, 0u, svc) ||
                (stage_mask & VK_PIPELINE_STAGE_HOST_BIT) != 0u) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            const auto* ev = st.record(ev_id, RecordedResourceType::Event, table.find_event(ev_id));
            if (ev == nullptr || ev->handle == VK_NULL_HANDLE) {
                return VK_ERROR_UNKNOWN;
            }
            if (opcode == QIV_VK_OP_vkCmdSetEvent) {
                vk->vkCmdSetEvent(cmd_buf, ev->handle, static_cast<VkPipelineStageFlags>(stage_mask));
                st.cb_event_state[ev_id] = VulkanResourceTable::EventSignalState{
                    .kind = VulkanResourceTable::EventSignalKind::CmdSetV1,
                    .v1_stage_mask = stage_mask,
                    .v2_dep_canonical = {},
                };
                st.event_ops.push_back(VulkanResourceTable::RecordedEventOp{
                    .op = VulkanResourceTable::RecordedEventOp::Op::SetV1,
                    .event_id = ev_id,
                    .wait_event_ids = {},
                    .stage_mask = stage_mask,
                    .v2_has_non_host_src = false,
                    .dep_v2_canonical = {},
                });
            } else {
                vk->vkCmdResetEvent(cmd_buf, ev->handle, static_cast<VkPipelineStageFlags>(stage_mask));
                st.cb_event_state[ev_id] = VulkanResourceTable::EventSignalState{};
                st.event_ops.push_back(VulkanResourceTable::RecordedEventOp{
                    .op = VulkanResourceTable::RecordedEventOp::Op::Reset,
                    .event_id = ev_id,
                    .wait_event_ids = {},
                    .stage_mask = 0u,
                    .v2_has_non_host_src = false,
                    .dep_v2_canonical = {},
                });
            }
            return VK_SUCCESS;
        }
        case QIV_VK_OP_vkCmdWaitEvents: {
            std::vector<uint64_t> ev_ids;
            uint32_t src_stage = 0u, dst_stage = 0u;
            if (!r.read_array(ev_ids, 256u) || !r.read_pod(src_stage) ||
                !r.read_pod(dst_stage) || ev_ids.empty() ||
                st.record_state.in_dynamic_rendering) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            std::vector<VkEvent> evs;
            evs.reserve(ev_ids.size());
            for (uint64_t id : ev_ids) {
                const auto* ev = st.record(id, RecordedResourceType::Event, table.find_event(id));
                if (ev == nullptr || ev->handle == VK_NULL_HANDLE) {
                    return VK_ERROR_UNKNOWN;
                }
                evs.push_back(ev->handle);
            }
            std::vector<VkMemoryBarrier> mems;
            std::vector<VkBufferMemoryBarrier> bufs;
            std::vector<VkImageMemoryBarrier> imgs;
            const VkResult br = read_dependency_v1_arrays(
                table, r, src_stage, dst_stage, st.resources,
                st.touched_sc_set, st.sc_exit_layouts, st.cb_layouts, mems, bufs, imgs);
            if (br != VK_SUCCESS) {
                return br;
            }
            bool all_known_in_cb = true;
            uint32_t known_stage_or = 0u;
            for (uint64_t id : ev_ids) {
                VulkanResourceTable::RecordedEventOp op{
                    .op = VulkanResourceTable::RecordedEventOp::Op::WaitV1,
                    .event_id = id,
                    .wait_event_ids = {},
                    .stage_mask = src_stage,
                    .v2_has_non_host_src = false,
                    .dep_v2_canonical = {},
                };
                if (const auto it = st.cb_event_state.find(id); it != st.cb_event_state.end()) {
                    if (!validate_event_wait_against_state(it->second, op)) {
                        return VK_ERROR_INITIALIZATION_FAILED;
                    }
                    if (it->second.kind == VulkanResourceTable::EventSignalKind::CmdSetV1) {
                        known_stage_or |= it->second.v1_stage_mask;
                    } else if (it->second.kind == VulkanResourceTable::EventSignalKind::HostSet) {
                        known_stage_or |= static_cast<uint32_t>(VK_PIPELINE_STAGE_HOST_BIT);
                    } else {
                        all_known_in_cb = false;
                    }
                } else {
                    all_known_in_cb = false;
                }
            }
            if (all_known_in_cb && src_stage != known_stage_or) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            st.event_ops.push_back(VulkanResourceTable::RecordedEventOp{
                .op = VulkanResourceTable::RecordedEventOp::Op::WaitV1,
                .event_id = ev_ids[0],
                .wait_event_ids = ev_ids,
                .stage_mask = src_stage,
                .v2_has_non_host_src = false,
                .dep_v2_canonical = {},
            });
            vk->vkCmdWaitEvents(
                cmd_buf,
                static_cast<uint32_t>(evs.size()), evs.data(),
                static_cast<VkPipelineStageFlags>(src_stage),
                static_cast<VkPipelineStageFlags>(dst_stage),
                static_cast<uint32_t>(mems.size()), mems.empty() ? nullptr : mems.data(),
                static_cast<uint32_t>(bufs.size()), bufs.empty() ? nullptr : bufs.data(),
                static_cast<uint32_t>(imgs.size()), imgs.empty() ? nullptr : imgs.data());
            return VK_SUCCESS;
        }
        case QIV_VK_OP_vkCmdSetEvent2:
        case QIV_VK_OP_vkCmdSetEvent2KHR: {
            auto fn = pick_fn(vk->vkCmdSetEvent2, vk->vkCmdSetEvent2KHR);
            if (fn == nullptr) {
                return VK_ERROR_EXTENSION_NOT_PRESENT;
            }
            uint64_t ev_id = 0ULL;
            if (!r.read_pod(ev_id) || st.record_state.in_render_pass) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            const auto* ev = st.record(ev_id, RecordedResourceType::Event, table.find_event(ev_id));
            if (ev == nullptr || ev->handle == VK_NULL_HANDLE) {
                return VK_ERROR_UNKNOWN;
            }
            DependencyV2Storage dep{};
            const VkResult dr = read_dependency_v2(
                table, r, st.record_state.in_render_pass, st.resources,
                st.touched_sc_set, st.sc_exit_layouts, st.cb_layouts, dep,
                /*apply_layout_transitions=*/false);
            if (dr != VK_SUCCESS) {
                return dr;
            }
            if (dep.dep.dependencyFlags != 0u || dep_v2_has_host_stage(dep)) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            auto canon = serialize_dep_v2_canonical(dep);
            st.cb_event_state[ev_id] = VulkanResourceTable::EventSignalState{
                .kind = VulkanResourceTable::EventSignalKind::CmdSetV2,
                .v1_stage_mask = 0u,
                .v2_dep_canonical = canon,
            };
            st.event_ops.push_back(VulkanResourceTable::RecordedEventOp{
                .op = VulkanResourceTable::RecordedEventOp::Op::SetV2,
                .event_id = ev_id,
                .wait_event_ids = {},
                .stage_mask = 0u,
                .v2_has_non_host_src = false,
                .dep_v2_canonical = std::move(canon),
            });
            fn(cmd_buf, ev->handle, &dep.dep);
            return VK_SUCCESS;
        }
        case QIV_VK_OP_vkCmdResetEvent2:
        case QIV_VK_OP_vkCmdResetEvent2KHR: {
            auto fn = pick_fn(vk->vkCmdResetEvent2, vk->vkCmdResetEvent2KHR);
            if (fn == nullptr) {
                return VK_ERROR_EXTENSION_NOT_PRESENT;
            }
            uint64_t ev_id = 0ULL;
            uint64_t stage_mask = 0ULL;
            if (!r.read_pod(ev_id) || !r.read_pod(stage_mask) ||
                st.record_state.in_render_pass ||
                !validate_stage_access_v2(stage_mask, 0ULL, svc) ||
                (stage_mask & VK_PIPELINE_STAGE_2_HOST_BIT) != 0ULL) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            const auto* ev = st.record(ev_id, RecordedResourceType::Event, table.find_event(ev_id));
            if (ev == nullptr || ev->handle == VK_NULL_HANDLE) {
                return VK_ERROR_UNKNOWN;
            }
            fn(cmd_buf, ev->handle, static_cast<VkPipelineStageFlags2>(stage_mask));
            st.cb_event_state[ev_id] = VulkanResourceTable::EventSignalState{};
            st.event_ops.push_back(VulkanResourceTable::RecordedEventOp{
                .op = VulkanResourceTable::RecordedEventOp::Op::Reset,
                .event_id = ev_id,
                .wait_event_ids = {},
                .stage_mask = 0u,
                .v2_has_non_host_src = false,
                .dep_v2_canonical = {},
            });
            return VK_SUCCESS;
        }
        case QIV_VK_OP_vkCmdWaitEvents2:
        case QIV_VK_OP_vkCmdWaitEvents2KHR: {
            auto fn = pick_fn(vk->vkCmdWaitEvents2, vk->vkCmdWaitEvents2KHR);
            if (fn == nullptr) {
                return VK_ERROR_EXTENSION_NOT_PRESENT;
            }
            std::vector<uint64_t> ev_ids;
            if (!r.read_array(ev_ids, 256u) || ev_ids.empty() ||
                st.record_state.in_dynamic_rendering) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            std::vector<VkEvent> evs;
            evs.reserve(ev_ids.size());
            for (uint64_t id : ev_ids) {
                const auto* ev = st.record(id, RecordedResourceType::Event, table.find_event(id));
                if (ev == nullptr || ev->handle == VK_NULL_HANDLE) {
                    return VK_ERROR_UNKNOWN;
                }
                evs.push_back(ev->handle);
            }
            std::deque<DependencyV2Storage> dep_arena;
            std::vector<VkDependencyInfo> dep_infos;
            std::vector<VulkanResourceTable::RecordedEventOp> pending_ops;
            dep_infos.reserve(evs.size());
            pending_ops.reserve(evs.size());
            for (size_t i = 0u; i < evs.size(); ++i) {
                auto& stor = dep_arena.emplace_back();
                const VkResult dr = read_dependency_v2(
                    table, r, st.record_state.in_render_pass, st.resources,
                    st.touched_sc_set, st.sc_exit_layouts, st.cb_layouts, stor);
                if (dr != VK_SUCCESS) {
                    return dr;
                }
                VulkanResourceTable::RecordedEventOp op{
                    .op = VulkanResourceTable::RecordedEventOp::Op::WaitV2,
                    .event_id = ev_ids[i],
                    .wait_event_ids = {},
                    .stage_mask = 0u,
                    .v2_has_non_host_src = dep_v2_has_non_host_src_stage(stor),
                    .dep_v2_canonical = serialize_dep_v2_canonical(stor),
                };
                if (const auto it = st.cb_event_state.find(ev_ids[i]); it != st.cb_event_state.end()) {
                    if (!validate_event_wait_against_state(it->second, op)) {
                        return VK_ERROR_INITIALIZATION_FAILED;
                    }
                }
                pending_ops.push_back(std::move(op));
                dep_infos.push_back(stor.dep);
            }
            for (auto& op : pending_ops) {
                st.event_ops.push_back(std::move(op));
            }
            fn(cmd_buf, static_cast<uint32_t>(evs.size()), evs.data(), dep_infos.data());
            return VK_SUCCESS;
        }
        case QIV_VK_OP_vkCmdWriteTimestamp2:
        case QIV_VK_OP_vkCmdWriteTimestamp2KHR: {
            auto fn = pick_fn(vk->vkCmdWriteTimestamp2, vk->vkCmdWriteTimestamp2KHR);
            if (fn == nullptr) {
                return VK_ERROR_EXTENSION_NOT_PRESENT;
            }
            uint64_t stage = 0ULL;
            uint64_t qp_id = 0ULL;
            uint32_t query = 0u;
            if (!r.read_pod(stage) || !r.read_pod(qp_id) || !r.read_pod(query)) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            const auto* qp = st.record(qp_id, RecordedResourceType::QueryPool, table.find_query_pool(qp_id));
            if (qp == nullptr || qp->handle == VK_NULL_HANDLE) {
                return VK_ERROR_UNKNOWN;
            }
            if (query >= qp->query_count ||
                !validate_stage_access_v2(stage, 0ULL, svc) ||
                std::popcount(stage) > 1 ||
                (stage & VK_PIPELINE_STAGE_2_HOST_BIT) != 0ULL ||
                qp->query_type != static_cast<uint32_t>(VK_QUERY_TYPE_TIMESTAMP)) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            st.query_ops.push_back(VulkanResourceTable::RecordedQueryOp{
                .op = VulkanResourceTable::RecordedQueryOp::Op::Write,
                .qp_id = qp_id,
                .first_query = query,
                .query_count = 1u,
            });
            fn(cmd_buf, static_cast<VkPipelineStageFlags2>(stage), qp->handle, query);
            return VK_SUCCESS;
        }
        case QIV_VK_OP_vkCmdCopyQueryPoolResults: {
            uint64_t qp_id = 0ULL;
            uint32_t first_query = 0u;
            uint32_t query_count = 0u;
            uint64_t dst_buf_id = 0ULL;
            uint64_t dst_offset = 0ULL;
            uint64_t stride = 0ULL;
            uint32_t flags = 0u;
            if (!r.read_pod(qp_id) || !r.read_pod(first_query) || !r.read_pod(query_count) ||
                !r.read_pod(dst_buf_id) || !r.read_pod(dst_offset) || !r.read_pod(stride) ||
                !r.read_pod(flags)) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            const auto* qp = st.record(qp_id, RecordedResourceType::QueryPool, table.find_query_pool(qp_id));
            if (qp == nullptr || qp->handle == VK_NULL_HANDLE) {
                return VK_ERROR_UNKNOWN;
            }
            const VulkanResourceTable::BufferEntry* dst_buf = nullptr;
            if (const VkResult br = lookup_usable_buffer(table, dst_buf_id, dst_buf, &st.resources); br != VK_SUCCESS) {
                return br;
            }
            const uint32_t kAllowedQueryResultFlags =
                static_cast<uint32_t>(VK_QUERY_RESULT_64_BIT) |
                static_cast<uint32_t>(VK_QUERY_RESULT_WAIT_BIT) |
                static_cast<uint32_t>(VK_QUERY_RESULT_WITH_AVAILABILITY_BIT) |
                static_cast<uint32_t>(VK_QUERY_RESULT_PARTIAL_BIT);
            if (st.record_state.in_render_pass ||
                (dst_buf->usage & VK_BUFFER_USAGE_TRANSFER_DST_BIT) == 0u ||
                (flags & ~kAllowedQueryResultFlags) != 0u ||
                (qp->query_type == static_cast<uint32_t>(VK_QUERY_TYPE_TIMESTAMP) &&
                 (flags & static_cast<uint32_t>(VK_QUERY_RESULT_PARTIAL_BIT)) != 0u) ||
                first_query >= qp->query_count || query_count > qp->query_count - first_query) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            const uint64_t elem_size = ((flags & VK_QUERY_RESULT_64_BIT) != 0u) ? 8ULL : 4ULL;
            const uint64_t values_per_query =
                uint64_t{qp->result_count_per_query} +
                (((flags & VK_QUERY_RESULT_WITH_AVAILABILITY_BIT) != 0u) ? 1ULL : 0ULL);
            const uint64_t per_query_bytes = values_per_query * elem_size;
            if ((dst_offset % elem_size) != 0ULL || (stride % elem_size) != 0ULL ||
                dst_offset >= dst_buf->size) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            if (query_count == 0u) {
                return VK_SUCCESS;
            }
            {
                uint64_t span = 0ULL;
                uint64_t total_stride_bytes = 0ULL;
                if (!checked_mul_u64(static_cast<uint64_t>(query_count), stride, total_stride_bytes) ||
                    total_stride_bytes > dst_buf->size - dst_offset ||
                    (query_count > 1u &&
                     (stride < per_query_bytes ||
                      !checked_mul_u64(static_cast<uint64_t>(query_count - 1u), stride, span) ||
                      span > std::numeric_limits<uint64_t>::max() - per_query_bytes ||
                      span + per_query_bytes > dst_buf->size - dst_offset)) ||
                    (query_count == 1u && per_query_bytes > dst_buf->size - dst_offset)) {
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
            }
            for (const auto& aq : st.active_queries) {
                if (aq.qp_id == qp_id &&
                    aq.query >= first_query && aq.query - first_query < query_count) {
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
            }
            if (query_count > 0u) {
                const bool wait_bit = (flags & static_cast<uint32_t>(VK_QUERY_RESULT_WAIT_BIT)) != 0u;
                st.query_ops.push_back(VulkanResourceTable::RecordedQueryOp{
                    .op = wait_bit ? VulkanResourceTable::RecordedQueryOp::Op::CopyWait
                                   : VulkanResourceTable::RecordedQueryOp::Op::Copy,
                    .qp_id = qp_id,
                    .first_query = first_query,
                    .query_count = query_count,
                });
            }
            vk->vkCmdCopyQueryPoolResults(
                cmd_buf,
                qp->handle,
                first_query,
                query_count,
                dst_buf->handle,
                dst_offset,
                stride,
                static_cast<VkQueryResultFlags>(flags));
            return VK_SUCCESS;
        }
        case QIV_VK_OP_vkCmdSetPatchControlPointsEXT:
        case QIV_VK_OP_vkCmdSetLogicOpEXT:
            return VK_ERROR_EXTENSION_NOT_PRESENT;
        default:
            return VK_ERROR_INITIALIZATION_FAILED;
    }
}

struct TransientCmdCleanupJob {
    VkDevice device = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
    std::mutex* pool_mutex = nullptr;
    const QivVkDispatchTable* vk = nullptr;
    std::shared_ptr<VulkanLiveCounters> counters;
    std::optional<VulkanHandleReservation> completion_fence_budget;
    VkFence unused_marker_fence = VK_NULL_HANDLE;
    std::vector<VkCommandBuffer> transient_cmd_bufs;
    std::vector<std::shared_ptr<TransientStagingBatch>> staging_batches;

    void release_resources() noexcept {
        if (unused_marker_fence != VK_NULL_HANDLE) {
            vk->vkDestroyFence(device, unused_marker_fence, nullptr);
            if (counters->backend_live_handles != nullptr) {
                counters->backend_live_handles->fetch_sub(1u, std::memory_order_relaxed);
            }
            unused_marker_fence = VK_NULL_HANDLE;
        }
        staging_batches.clear();
        if (!transient_cmd_bufs.empty() && device != VK_NULL_HANDLE &&
            pool != VK_NULL_HANDLE && vk != nullptr && vk->vkFreeCommandBuffers != nullptr) {
            if (pool_mutex != nullptr) {
                std::lock_guard pool_lock(*pool_mutex);
                vk->vkFreeCommandBuffers(
                    device,
                    pool,
                    static_cast<uint32_t>(transient_cmd_bufs.size()),
                    transient_cmd_bufs.data());
            } else {
                vk->vkFreeCommandBuffers(
                    device,
                    pool,
                    static_cast<uint32_t>(transient_cmd_bufs.size()),
                    transient_cmd_bufs.data());
            }
            if (counters) {
                counters->track(-static_cast<int32_t>(transient_cmd_bufs.size()));
            }
            transient_cmd_bufs.clear();
        }
    }
};

[[nodiscard]] VkResult allocate_and_record_swapchain_barrier_cb(
    const VulkanHostServices& svc,
    const std::shared_ptr<VulkanLiveCounters>& counters,
    std::span<const VkImageMemoryBarrier> barriers,
    VkPipelineStageFlags src_stage,
    VkPipelineStageFlags dst_stage,
    VkCommandBuffer& out_cmd_buf) {
    out_cmd_buf = VK_NULL_HANDLE;
    if (svc.transient_cmd_pool == VK_NULL_HANDLE || svc.vk->vkAllocateCommandBuffers == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    VulkanHandleReservation allocation(counters, 1u);
    if (!allocation) {
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    auto do_record = [&]() -> VkResult {
        VkCommandBufferAllocateInfo ai{};
        ai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        ai.commandPool = svc.transient_cmd_pool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1u;
        VkResult res = svc.vk->vkAllocateCommandBuffers(svc.device, &ai, &out_cmd_buf);
        if (res != VK_SUCCESS || out_cmd_buf == VK_NULL_HANDLE) {
            return (res != VK_SUCCESS) ? res : VK_ERROR_OUT_OF_HOST_MEMORY;
        }
        allocation.commit();

        VkCommandBufferBeginInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        res = svc.vk->vkBeginCommandBuffer(out_cmd_buf, &bi);
        if (res != VK_SUCCESS) {
            svc.vk->vkFreeCommandBuffers(svc.device, svc.transient_cmd_pool, 1u, &out_cmd_buf);
            counters->track(-1);
            out_cmd_buf = VK_NULL_HANDLE;
            return res;
        }
        if (!barriers.empty()) {
            svc.vk->vkCmdPipelineBarrier(
                out_cmd_buf,
                src_stage,
                dst_stage,
                0u,
                0u, nullptr,
                0u, nullptr,
                static_cast<uint32_t>(barriers.size()),
                barriers.data());
        }
        res = svc.vk->vkEndCommandBuffer(out_cmd_buf);
        if (res != VK_SUCCESS) {
            svc.vk->vkFreeCommandBuffers(svc.device, svc.transient_cmd_pool, 1u, &out_cmd_buf);
            counters->track(-1);
            out_cmd_buf = VK_NULL_HANDLE;
            return res;
        }
        return VK_SUCCESS;
    };

    if (svc.transient_cmd_pool_mutex != nullptr) {
        std::lock_guard pool_lock(*svc.transient_cmd_pool_mutex);
        return do_record();
    }
    return do_record();
}

#ifdef _WIN32
struct KeyedMutexChainStorage {
    std::vector<VkDeviceMemory> syncs;
    std::vector<uint64_t> acquire_keys;
    std::vector<uint32_t> acquire_timeouts;
    std::vector<uint64_t> release_keys;
    VkWin32KeyedMutexAcquireReleaseInfoKHR info{};

    void build(std::span<const VkDeviceMemory> memories) {
        syncs.assign(memories.begin(), memories.end());
        acquire_keys.assign(syncs.size(), 0ULL);
        acquire_timeouts.assign(syncs.size(), kKeyedMutexTimeoutMs);
        release_keys.assign(syncs.size(), 0ULL);
        info = VkWin32KeyedMutexAcquireReleaseInfoKHR{};
        info.sType = VK_STRUCTURE_TYPE_WIN32_KEYED_MUTEX_ACQUIRE_RELEASE_INFO_KHR;
        info.acquireCount = static_cast<uint32_t>(syncs.size());
        info.pAcquireSyncs = syncs.data();
        info.pAcquireKeys = acquire_keys.data();
        info.pAcquireTimeouts = acquire_timeouts.data();
        info.releaseCount = static_cast<uint32_t>(syncs.size());
        info.pReleaseSyncs = syncs.data();
        info.pReleaseKeys = release_keys.data();
    }
};
#endif

template <typename EntryT>
void touch_last_use(EntryT* entry, uint64_t serial) noexcept {
    if (entry != nullptr && entry->last_use_serial < serial) {
        entry->last_use_serial = serial;
    }
}

void stamp_buffer_and_parent(VulkanResourceTable& table, uint64_t buf_id, uint64_t serial) noexcept {
    if (auto* buf = table.find_buffer(buf_id)) {
        touch_last_use(buf, serial);
        if (buf->bound_memory_id != 0ULL) {
            touch_last_use(table.find_memory(buf->bound_memory_id), serial);
        }
    }
}

void stamp_image_and_parent(VulkanResourceTable& table, uint64_t img_id, uint64_t serial) noexcept {
    if (auto* img = table.find_image(img_id)) {
        touch_last_use(img, serial);
        if (img->bound_memory_id != 0ULL) {
            touch_last_use(table.find_memory(img->bound_memory_id), serial);
        }
    }
}

void stamp_image_view_and_parents(VulkanResourceTable& table, uint64_t iv_id, uint64_t serial) noexcept {
    if (auto* iv = table.find_image_view(iv_id)) {
        touch_last_use(iv, serial);
        if (iv->image_id != 0ULL) {
            stamp_image_and_parent(table, iv->image_id, serial);
        }
    }
}

void stamp_recorded_resources(
    VulkanResourceTable& table, const RecordedResources& resources, uint64_t serial) noexcept {
    for (const auto& [id, resource] : resources) {
        switch (resource.type) {
            case RecordedResourceType::Buffer:
                stamp_buffer_and_parent(table, id, serial);
                break;
            case RecordedResourceType::Image:
                stamp_image_and_parent(table, id, serial);
                break;
            case RecordedResourceType::ImageView:
                stamp_image_view_and_parents(table, id, serial);
                break;
            case RecordedResourceType::DescriptorSet:
                if (auto* set = table.find_descriptor_set(id)) {
                    touch_last_use(set, serial);
                    touch_last_use(table.find_descriptor_pool(set->pool_id), serial);
                    if (set->layout_def) {
                        for (const auto& [binding_idx, spec] : set->layout_def->bindings) {
                            (void)binding_idx;
                            for (uint64_t sid : spec.immutable_sampler_ids) {
                                touch_last_use(table.find_sampler(sid), serial);
                            }
                        }
                    }
                    for (const auto& [slot, used] : set->slots) {
                        (void)slot;
                        if (used.sampler_id != 0ULL) {
                            touch_last_use(table.find_sampler(used.sampler_id), serial);
                        }
                        if (used.image_view_id != 0ULL) {
                            stamp_image_view_and_parents(table, used.image_view_id, serial);
                        }
                        if (used.buffer_id != 0ULL) {
                            stamp_buffer_and_parent(table, used.buffer_id, serial);
                        }
                        if (used.buffer_view_id != 0ULL) {
                            if (auto* bv = table.find_buffer_view(used.buffer_view_id)) {
                                touch_last_use(bv, serial);
                                if (bv->buffer_id != 0ULL) {
                                    stamp_buffer_and_parent(table, bv->buffer_id, serial);
                                }
                            }
                        }
                    }
                }
                break;
            case RecordedResourceType::Pipeline:
                touch_last_use(table.find_pipeline(id), serial);
                break;
            case RecordedResourceType::PipelineLayout:
                touch_last_use(table.find_pipeline_layout(id), serial);
                break;
            case RecordedResourceType::RenderPass:
                touch_last_use(table.find_render_pass(id), serial);
                break;
            case RecordedResourceType::Framebuffer:
                if (auto* fb = table.find_framebuffer(id)) {
                    touch_last_use(fb, serial);
                    if (fb->render_pass_id != 0ULL) {
                        touch_last_use(table.find_render_pass(fb->render_pass_id), serial);
                    }
                    for (uint64_t vid : fb->view_ids) {
                        stamp_image_view_and_parents(table, vid, serial);
                    }
                    for (uint64_t iid : fb->image_ids) {
                        stamp_image_and_parent(table, iid, serial);
                    }
                }
                break;
            case RecordedResourceType::Event:
                touch_last_use(table.find_event(id), serial);
                break;
            case RecordedResourceType::QueryPool:
                touch_last_use(table.find_query_pool(id), serial);
                break;
        }
    }
}

void stamp_last_use_for_submit(
    VulkanResourceTable& table,
    uint64_t serial,
    VulkanResourceTable::FenceEntry* guest_fence_entry,
    const std::vector<uint64_t>& all_sem_ids,
    const std::vector<uint64_t>& all_submitted_cb_ids) noexcept {
    if (serial == 0ULL) {
        return;
    }
    touch_last_use(guest_fence_entry, serial);
    for (uint64_t sem_id : all_sem_ids) {
        touch_last_use(table.find_semaphore(sem_id), serial);
    }
    for (uint64_t cb_id : all_submitted_cb_ids) {
        auto* cb = table.find_command_buffer(cb_id);
        if (cb == nullptr) {
            continue;
        }
        touch_last_use(cb, serial);
        touch_last_use(table.find_command_pool(cb->pool_id), serial);
        stamp_recorded_resources(table, cb->resources, serial);
        for (const auto& sec_ref : cb->executed_secondary_cbs) {
            auto* scb = table.find_command_buffer(sec_ref.cb_id);
            if (scb == nullptr) {
                continue;
            }
            touch_last_use(scb, serial);
            touch_last_use(table.find_command_pool(scb->pool_id), serial);
            stamp_recorded_resources(table, scb->resources, serial);
        }
    }
}

// Executes one QueueSubmit / QueueSubmit2 call with optional keyed-mutex chaining,
// external-to-graphics ownership acquisition, guest fence + SyncThread completion fence.
template <typename SubmitFn, typename EmptySyncSubmitFn>
[[nodiscard]] VkResult execute_queue_submits_with_sync(
    VulkanResourceTable& table,
    uint64_t fence_id,
    uint64_t sync_id,
    const std::vector<uint64_t>& all_submitted_cb_ids,
    const std::vector<uint64_t>& all_sem_ids,
    const std::shared_ptr<TransientCmdCleanupJob>& cleanup_job,
    SubmitFn&& submit_fn,
    EmptySyncSubmitFn&& empty_sync_submit_fn) {
    const auto& svc = table.services();
    const auto* vk = svc.vk;

    VulkanResourceTable::FenceEntry* guest_fence_entry = nullptr;
    VkFence guest_fence = VK_NULL_HANDLE;
    if (fence_id != 0ULL) {
        auto* gf = table.find_fence(fence_id);
        if (gf == nullptr || gf->handle == VK_NULL_HANDLE) {
            cleanup_job->release_resources();
            return VK_ERROR_UNKNOWN;
        }
        if (gf->last_use_serial > table.completed_serial()) {
            cleanup_job->release_resources();
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        guest_fence_entry = gf;
        guest_fence = gf->handle;
    }

    // Validate image subresource layout continuity across submitted command buffers before reaching host queue.
    VulkanResourceTable::ImageSubresourceLayoutMap submit_layout_overlay;
    {
        auto apply_cb_layouts = [&](const VulkanResourceTable::CommandBufferEntry* cb) -> bool {
            if (cb == nullptr) {
                return true;
            }
            for (const auto& [img_id, req_map] : cb->image_layout_first_required) {
                const auto* img = table.find_image(img_id);
                if (img == nullptr || img->is_swapchain_image) {
                    continue;
                }
                const auto ov_img_it = submit_layout_overlay.find(img_id);
                for (const auto& [sub_key, expected_lay] : req_map) {
                    uint32_t cur_lay = img->current_layout;
                    if (ov_img_it != submit_layout_overlay.end()) {
                        if (const auto kit = ov_img_it->second.find(sub_key); kit != ov_img_it->second.end()) {
                            cur_lay = kit->second;
                        } else if (const auto iit = img->subresource_layouts.find(sub_key);
                                   iit != img->subresource_layouts.end()) {
                            cur_lay = iit->second;
                        }
                    } else if (const auto iit = img->subresource_layouts.find(sub_key);
                               iit != img->subresource_layouts.end()) {
                        cur_lay = iit->second;
                    }
                    bool is_d = false;
                    bool is_s = false;
                    image_plane_aspects(img->host_format, sub_key >> 24u, is_d, is_s);
                    if (!image_layouts_match(expected_lay, cur_lay, is_d, is_s)) {
                        return false;
                    }
                }
            }
            for (const auto& [img_id, exit_map] : cb->image_layout_exit) {
                auto& ov = submit_layout_overlay[img_id];
                for (const auto& [sub_key, new_lay] : exit_map) {
                    ov[sub_key] = new_lay;
                }
            }
            return true;
        };
        for (uint64_t cb_id : all_submitted_cb_ids) {
            const auto* cb = table.find_command_buffer(cb_id);
            if (!apply_cb_layouts(cb)) {
                cleanup_job->release_resources();
                return VK_ERROR_INITIALIZATION_FAILED;
            }
        }
    }

    // Validate event signal/wait continuity across submitted command buffers before reaching host queue.
    std::unordered_map<uint64_t, VulkanResourceTable::EventSignalState> submit_event_overlay;
    {
        auto apply_cb_events = [&](const VulkanResourceTable::CommandBufferEntry* cb) -> bool {
            if (cb == nullptr) {
                return true;
            }
            for (const auto& op : cb->event_ops) {
                using Op = VulkanResourceTable::RecordedEventOp::Op;
                if (op.op == Op::SetV1) {
                    submit_event_overlay[op.event_id] = VulkanResourceTable::EventSignalState{
                        .kind = VulkanResourceTable::EventSignalKind::CmdSetV1,
                        .v1_stage_mask = op.stage_mask,
                        .v2_dep_canonical = {},
                    };
                } else if (op.op == Op::SetV2) {
                    submit_event_overlay[op.event_id] = VulkanResourceTable::EventSignalState{
                        .kind = VulkanResourceTable::EventSignalKind::CmdSetV2,
                        .v1_stage_mask = 0u,
                        .v2_dep_canonical = op.dep_v2_canonical,
                    };
                } else if (op.op == Op::Reset) {
                    submit_event_overlay[op.event_id] = VulkanResourceTable::EventSignalState{};
                } else if (op.op == Op::WaitV1) {
                    const auto lookup_ev_state = [&](uint64_t eid) -> const VulkanResourceTable::EventSignalState* {
                        if (const auto oit = submit_event_overlay.find(eid); oit != submit_event_overlay.end()) {
                            return &oit->second;
                        }
                        if (const auto* ev = table.find_event(eid)) {
                            return &ev->signal_state;
                        }
                        return nullptr;
                    };
                    uint32_t expected_mask = 0u;
                    const auto& ids = op.wait_event_ids;
                    const size_t n = ids.empty() ? 1u : ids.size();
                    for (size_t k = 0u; k < n; ++k) {
                        const uint64_t eid = ids.empty() ? op.event_id : ids[k];
                        const auto* cur = lookup_ev_state(eid);
                        if (cur == nullptr || !validate_event_wait_against_state(*cur, op, /*require_signaled=*/true)) {
                            return false;
                        }
                        if (cur->kind == VulkanResourceTable::EventSignalKind::CmdSetV1) {
                            expected_mask |= cur->v1_stage_mask;
                        } else if (cur->kind == VulkanResourceTable::EventSignalKind::HostSet) {
                            expected_mask |= static_cast<uint32_t>(VK_PIPELINE_STAGE_HOST_BIT);
                        }
                    }
                    if (op.stage_mask != expected_mask) {
                        return false;
                    }
                } else {
                    const VulkanResourceTable::EventSignalState* cur = nullptr;
                    if (const auto oit = submit_event_overlay.find(op.event_id); oit != submit_event_overlay.end()) {
                        cur = &oit->second;
                    } else if (const auto* ev = table.find_event(op.event_id)) {
                        cur = &ev->signal_state;
                    }
                    if (cur == nullptr || !validate_event_wait_against_state(*cur, op, /*require_signaled=*/true)) {
                        return false;
                    }
                }
            }
            return true;
        };
        for (uint64_t cb_id : all_submitted_cb_ids) {
            const auto* cb = table.find_command_buffer(cb_id);
            if (!apply_cb_events(cb)) {
                cleanup_job->release_resources();
                return VK_ERROR_INITIALIZATION_FAILED;
            }
        }
    }

    // Track query written/reset state across submitted command buffers and reject CopyWait on unwritten queries
    // so host/GPU query-wait paths can never deadlock on an unwritten query (Finding #49).
    std::unordered_map<uint64_t, std::vector<uint8_t>> submit_query_overlay;
    {
        auto get_query_state = [&](uint64_t qp_id) -> std::vector<uint8_t>* {
            if (const auto it = submit_query_overlay.find(qp_id); it != submit_query_overlay.end()) {
                return &it->second;
            }
            const auto* qp = table.find_query_pool(qp_id);
            if (qp == nullptr) {
                return nullptr;
            }
            auto [ins_it, _] = submit_query_overlay.emplace(qp_id, qp->written_queries);
            return &ins_it->second;
        };
        for (uint64_t cb_id : all_submitted_cb_ids) {
            const auto* cb = table.find_command_buffer(cb_id);
            if (cb == nullptr) {
                continue;
            }
            for (const auto& op : cb->query_ops) {
                auto* vec = get_query_state(op.qp_id);
                if (vec == nullptr || op.first_query > vec->size() ||
                    op.query_count > vec->size() - op.first_query) {
                    cleanup_job->release_resources();
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
                using QOp = VulkanResourceTable::RecordedQueryOp::Op;
                using QState = VulkanResourceTable::QueryPoolEntry;
                if (op.op == QOp::Reset) {
                    std::fill_n(
                        vec->begin() + static_cast<std::ptrdiff_t>(op.first_query),
                        op.query_count,
                        QState::kStateReset);
                } else if (op.op == QOp::Write) {
                    for (uint32_t q = 0u; q < op.query_count; ++q) {
                        if ((*vec)[op.first_query + q] != QState::kStateReset) {
                            cleanup_job->release_resources();
                            return VK_ERROR_INITIALIZATION_FAILED;
                        }
                    }
                    std::fill_n(
                        vec->begin() + static_cast<std::ptrdiff_t>(op.first_query),
                        op.query_count,
                        QState::kStateWritten);
                } else {
                    const uint8_t min_state =
                        (op.op == QOp::CopyWait) ? QState::kStateWritten : QState::kStateReset;
                    for (uint32_t q = 0u; q < op.query_count; ++q) {
                        if ((*vec)[op.first_query + q] < min_state) {
                            cleanup_job->release_resources();
                            return VK_ERROR_INITIALIZATION_FAILED;
                        }
                    }
                }
            }
        }
    }

    // Validate host-visible indirect draw/dispatch buffer payloads before host queue submission so mutated
    // indirect counts cannot trigger GPU TDR DoS or teardown drain leaks (Finding #50).
    std::unordered_set<uint64_t> indirect_mem_ids;
    {
        auto fail_indirect = [&]() {
            cleanup_job->release_resources();
            return VK_ERROR_INITIALIZATION_FAILED;
        };
        const bool allow_first_inst =
            svc.physical_device == VK_NULL_HANDLE ||
            (svc.host_caps.feature_bits & kVkFeatDrawIndirectFirstInstance) != 0ULL;
        for (uint64_t cb_id : all_submitted_cb_ids) {
            const auto* cb = table.find_command_buffer(cb_id);
            if (cb == nullptr) {
                continue;
            }
            for (const auto& op : cb->indirect_ops) {
                const auto* buf = table.find_buffer(op.buffer_id);
                if (buf == nullptr || buf->bound_memory_id == 0ULL) {
                    return fail_indirect();
                }
                const auto* mem = table.find_memory(buf->bound_memory_id);
                if (mem == nullptr) {
                    return fail_indirect();
                }
                if (mem->mapped_ptr == nullptr) {
                    continue;
                }
                indirect_mem_ids.insert(buf->bound_memory_id);
                const auto* mem_bytes = static_cast<const uint8_t*>(mem->mapped_ptr);
                uint32_t count = op.draw_count;
                using IKind = VulkanResourceTable::RecordedIndirectOp::Kind;
                if (op.kind == IKind::DrawIndirectCount || op.kind == IKind::DrawIndexedIndirectCount) {
                    const auto* cbuf = table.find_buffer(op.count_buffer_id);
                    if (cbuf == nullptr || cbuf->bound_memory_id == 0ULL) {
                        return fail_indirect();
                    }
                    const auto* cmem = table.find_memory(cbuf->bound_memory_id);
                    if (cmem == nullptr) {
                        return fail_indirect();
                    }
                    if (cmem->mapped_ptr != nullptr) {
                        indirect_mem_ids.insert(cbuf->bound_memory_id);
                        if (cbuf->bound_memory_offset > cmem->allocation_size ||
                            op.count_offset > cmem->allocation_size - cbuf->bound_memory_offset ||
                            sizeof(uint32_t) > cmem->allocation_size - cbuf->bound_memory_offset - op.count_offset) {
                            return fail_indirect();
                        }
                        uint32_t actual_count = 0u;
                        std::memcpy(
                            &actual_count,
                            static_cast<const uint8_t*>(cmem->mapped_ptr) + cbuf->bound_memory_offset + op.count_offset,
                            sizeof(actual_count));
                        count = std::min(actual_count, op.draw_count);
                    }
                }
                if (op.kind == IKind::DispatchIndirect) {
                    if (buf->bound_memory_offset > mem->allocation_size ||
                        op.offset > mem->allocation_size - buf->bound_memory_offset ||
                        sizeof(VkDispatchIndirectCommand) >
                            mem->allocation_size - buf->bound_memory_offset - op.offset) {
                        return fail_indirect();
                    }
                    VkDispatchIndirectCommand dc{};
                    std::memcpy(&dc, mem_bytes + buf->bound_memory_offset + op.offset, sizeof(dc));
                    if (svc.has_device_limits &&
                        (dc.x > svc.device_limits.maxComputeWorkGroupCount[0] ||
                         dc.y > svc.device_limits.maxComputeWorkGroupCount[1] ||
                         dc.z > svc.device_limits.maxComputeWorkGroupCount[2])) {
                        return fail_indirect();
                    }
                    uint64_t xy = 0ULL;
                    uint64_t xyz = 0ULL;
                    if (!checked_mul_u64(uint64_t{dc.x}, uint64_t{dc.y}, xy) ||
                        !checked_mul_u64(xy, uint64_t{dc.z}, xyz) ||
                        xyz > kMaxWorkGroupsPerDispatch) {
                        return fail_indirect();
                    }
                } else if (op.kind == IKind::DrawIndirect || op.kind == IKind::DrawIndirectCount) {
                    uint64_t total_verts = 0ULL;
                    for (uint32_t i = 0u; i < count; ++i) {
                        uint64_t step = 0ULL;
                        if (!checked_mul_u64(uint64_t{i}, uint64_t{op.stride}, step) ||
                            buf->bound_memory_offset > mem->allocation_size ||
                            op.offset > mem->allocation_size - buf->bound_memory_offset ||
                            step > mem->allocation_size - buf->bound_memory_offset - op.offset ||
                            sizeof(VkDrawIndirectCommand) >
                                mem->allocation_size - buf->bound_memory_offset - op.offset - step) {
                            return fail_indirect();
                        }
                        VkDrawIndirectCommand dc{};
                        std::memcpy(&dc, mem_bytes + buf->bound_memory_offset + op.offset + step, sizeof(dc));
                        const uint64_t verts = uint64_t{dc.vertexCount} * uint64_t{dc.instanceCount};
                        if (dc.instanceCount > kMaxInstancesPerDraw ||
                            verts > kMaxVerticesPerDraw || total_verts > kMaxVerticesPerCmdBuffer - verts ||
                            uint64_t{dc.firstVertex} + uint64_t{dc.vertexCount} >
                                std::numeric_limits<uint32_t>::max() ||
                            uint64_t{dc.firstInstance} + uint64_t{dc.instanceCount} >
                                std::numeric_limits<uint32_t>::max() ||
                            (!allow_first_inst && dc.firstInstance != 0u)) {
                            return fail_indirect();
                        }
                        total_verts += verts;
                    }
                } else {
                    uint64_t total_verts = 0ULL;
                    for (uint32_t i = 0u; i < count; ++i) {
                        uint64_t step = 0ULL;
                        if (!checked_mul_u64(uint64_t{i}, uint64_t{op.stride}, step) ||
                            buf->bound_memory_offset > mem->allocation_size ||
                            op.offset > mem->allocation_size - buf->bound_memory_offset ||
                            step > mem->allocation_size - buf->bound_memory_offset - op.offset ||
                            sizeof(VkDrawIndexedIndirectCommand) >
                                mem->allocation_size - buf->bound_memory_offset - op.offset - step) {
                            return fail_indirect();
                        }
                        VkDrawIndexedIndirectCommand dc{};
                        std::memcpy(&dc, mem_bytes + buf->bound_memory_offset + op.offset + step, sizeof(dc));
                        const uint64_t verts = uint64_t{dc.indexCount} * uint64_t{dc.instanceCount};
                        if (dc.instanceCount > kMaxInstancesPerDraw ||
                            verts > kMaxVerticesPerDraw || total_verts > kMaxVerticesPerCmdBuffer - verts ||
                            uint64_t{dc.firstIndex} + uint64_t{dc.indexCount} >
                                std::numeric_limits<uint32_t>::max() ||
                            uint64_t{dc.firstInstance} + uint64_t{dc.instanceCount} >
                                std::numeric_limits<uint32_t>::max() ||
                            (!allow_first_inst && dc.firstInstance != 0u)) {
                            return fail_indirect();
                        }
                        total_verts += verts;
                    }
                }
            }
        }
    }

    VkFence comp_fence = VK_NULL_HANDLE;
    if (svc.sync_thread != nullptr) {
        cleanup_job->completion_fence_budget.emplace(table.live_counters(), 1u);
        if (!*cleanup_job->completion_fence_budget) {
            cleanup_job->release_resources();
            return VK_ERROR_OUT_OF_DEVICE_MEMORY;
        }
        VkFenceCreateInfo fci{};
        fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        const VkResult fres = vk->vkCreateFence(svc.device, &fci, nullptr, &comp_fence);
        if (fres != VK_SUCCESS || comp_fence == VK_NULL_HANDLE) {
            cleanup_job->release_resources();
            return (fres != VK_SUCCESS) ? fres : VK_ERROR_OUT_OF_DEVICE_MEMORY;
        }
        // VulkanBackend SyncThread destroy_hook_ decrements live_vk_handles directly (not session counter).
        if (svc.live_vk_handles != nullptr) {
            svc.live_vk_handles->fetch_add(1u, std::memory_order_relaxed);
        }
    }

    VkResult submit_res = VK_SUCCESS;
    VkResult marker_res = VK_SUCCESS;
    uint64_t serial = 0ULL;
    auto submit = [&](VulkanSyncThread::FenceSubmission* completion) {
        if (guest_fence != VK_NULL_HANDLE) {
            submit_res = submit_fn(guest_fence);
            if (submit_res == VK_SUCCESS && comp_fence != VK_NULL_HANDLE) {
                marker_res = empty_sync_submit_fn(comp_fence);
            }
        } else {
            submit_res = submit_fn(comp_fence);
        }

        if (submit_res == VK_SUCCESS && svc.vk_submissions_count != nullptr) {
            svc.vk_submissions_count->fetch_add(1ULL, std::memory_order_relaxed);
        }

        if (submit_res == VK_SUCCESS && completion != nullptr) {
            serial = (svc.next_sync_serial != nullptr)
                         ? svc.next_sync_serial->fetch_add(1ULL, std::memory_order_relaxed)
                         : svc.sync_thread->submitted_serial() + 1ULL;
            completion->serial = serial;
            if (marker_res != VK_SUCCESS) {
                // The real submission already owns the guest fence. Preserve that completion
                // proof and prevent any further wire operation from resetting or destroying it.
                completion->fence_raw = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(guest_fence));
                completion->sync_id = 0ULL;
                completion->destroy_on_done = false;
                cleanup_job->unused_marker_fence = comp_fence;
                table.mark_protocol_violation();
            }
        }
        return submit_res == VK_SUCCESS;
    };

    {
        std::unique_lock<std::mutex> q_lock;
        if (svc.queue_mutex != nullptr) {
            q_lock = std::unique_lock<std::mutex>(*svc.queue_mutex);
        }
        if (svc.sync_thread != nullptr) {
            const uint64_t fence_raw = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(comp_fence));
            const bool accepted = svc.sync_thread->submit_fence(
                {fence_raw, sync_id, 0ULL, true},
                [&](VulkanSyncThread::FenceSubmission& completion) { return submit(&completion); },
                [cleanup_job]() { cleanup_job->release_resources(); },
                [cleanup_job]() { cleanup_job->release_resources(); });
            if (!accepted) {
                submit_res = VK_ERROR_OUT_OF_HOST_MEMORY;
            }
        } else {
            // The injected synchronous dispatch used by the portable decoder tests has no worker.
            (void)submit(nullptr);
        }
    }

    if (submit_res != VK_SUCCESS) {
        if (comp_fence != VK_NULL_HANDLE) {
            vk->vkDestroyFence(svc.device, comp_fence, nullptr);
            if (svc.live_vk_handles != nullptr) {
                svc.live_vk_handles->fetch_sub(1u, std::memory_order_relaxed);
            }
        }
        cleanup_job->release_resources();
        return submit_res;
    }
    if (guest_fence_entry != nullptr) {
        guest_fence_entry->submitted = true;
        guest_fence_entry->signaled = true;
    }
    for (const auto& [img_id, exit_map] : submit_layout_overlay) {
        if (auto* img = table.find_image(img_id)) {
            for (const auto& [sub_key, new_lay] : exit_map) {
                img->subresource_layouts[sub_key] = new_lay;
            }
        }
    }
    for (const auto& [ev_id, ev_state] : submit_event_overlay) {
        if (auto* ev = table.find_event(ev_id)) {
            ev->signal_state = ev_state;
        }
    }
    for (auto& [qp_id, q_written] : submit_query_overlay) {
        if (auto* qp = table.find_query_pool(qp_id)) {
            qp->written_queries = std::move(q_written);
        }
    }

    if (serial > 0ULL) {
        table.note_sync_serial(serial);
        stamp_last_use_for_submit(table, serial, guest_fence_entry, all_sem_ids, all_submitted_cb_ids);
        for (uint64_t mem_id : indirect_mem_ids) {
            if (auto* m = table.find_memory(mem_id); m != nullptr && serial > m->indirect_use_serial) {
                m->indirect_use_serial = serial;
            }
        }
    } else {
        cleanup_job->release_resources();
    }

    // Transfer ONE_TIME_SUBMIT transient staging ownership + update swapchain layout/ownership state.
    for (uint64_t cb_id : all_submitted_cb_ids) {
        auto* cb = table.find_command_buffer(cb_id);
        if (cb == nullptr) {
            continue;
        }
        if ((cb->begin_flags & VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT) != 0u) {
            cb->recorded_staging.reset();
            cb->valid_executable = false;
        }
        for (const auto& sec_ref : cb->executed_secondary_cbs) {
            if (auto* sec_cb = table.find_command_buffer(sec_ref.cb_id);
                sec_cb != nullptr &&
                (sec_cb->begin_flags & VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT) != 0u) {
                sec_cb->recorded_staging.reset();
                sec_cb->valid_executable = false;
            }
        }
        for (uint64_t sc_img_id : cb->touched_swapchain_image_ids) {
            if (auto* b = table.find_swapchain_binding_mut(sc_img_id)) {
                if (serial > b->last_submit_serial) {
                    b->last_submit_serial = serial;
                }
            }
        }
        for (const auto& [sc_img_id, exit_layout] : cb->swapchain_exit_layouts) {
            if (auto* b = table.find_swapchain_binding_mut(sc_img_id)) {
                b->current_layout = exit_layout;
                b->owned_by_external = false;
                if (serial > b->last_submit_serial) {
                    b->last_submit_serial = serial;
                }
            }
        }
    }

    return marker_res;
}

[[nodiscard]] VkResult collect_cb_batch_metadata(
    VulkanResourceTable& table,
    std::span<const uint64_t> cb_ids,
    const std::shared_ptr<TransientCmdCleanupJob>& cleanup_job,
    std::unordered_set<uint64_t>& already_acquired_in_call,
    std::unordered_set<uint64_t>& exclusive_cb_ids,
    std::vector<VkDeviceMemory>& out_km_mems,
    std::vector<VkImageMemoryBarrier>& out_ext_acquire_barriers) {
    out_km_mems.clear();
    out_ext_acquire_barriers.clear();
    std::unordered_set<uint64_t> seen_sc_imgs;
    const auto& svc = table.services();

    auto can_execute = [&](uint64_t id, const VulkanResourceTable::CommandBufferEntry& cb) {
        const bool simultaneous = (cb.begin_flags & VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT) != 0u;
        const bool one_time = (cb.begin_flags & VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT) != 0u;
        return ((simultaneous && !one_time) || exclusive_cb_ids.insert(id).second) &&
            recorded_resources_live(table, cb.resources);
    };

    auto validate_and_collect_secondary_cbs = [&](VulkanResourceTable::CommandBufferEntry* cb) -> VkResult {
        if (cb->recorded_staging) {
            cleanup_job->staging_batches.push_back(cb->recorded_staging);
        }
        for (const auto& sec_ref : cb->executed_secondary_cbs) {
            auto* sec_cb = table.find_command_buffer(sec_ref.cb_id);
            if (sec_cb == nullptr || sec_cb->handle == VK_NULL_HANDLE ||
                sec_cb->level != VK_COMMAND_BUFFER_LEVEL_SECONDARY ||
                !sec_cb->has_recorded_commands || !sec_cb->valid_executable ||
                sec_cb->record_epoch != sec_ref.record_epoch ||
                !can_execute(sec_ref.cb_id, *sec_cb)) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            if (sec_cb->recorded_staging) {
                cleanup_job->staging_batches.push_back(sec_cb->recorded_staging);
            }
        }
        return VK_SUCCESS;
    };

    bool suspended_rendering = false;
    VulkanResourceTable::DynamicRenderingSignature suspended_sig{};
    for (uint64_t cb_id : cb_ids) {
        auto* cb = table.find_command_buffer(cb_id);
        if (cb == nullptr || cb->handle == VK_NULL_HANDLE) {
            return VK_ERROR_UNKNOWN;
        }
        if (cb->level != VK_COMMAND_BUFFER_LEVEL_PRIMARY ||
            !cb->has_recorded_commands || !cb->valid_executable ||
            !can_execute(cb_id, *cb)) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        if (suspended_rendering) {
            if (!cb->starts_resuming_rendering || !(cb->start_resume_sig == suspended_sig)) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            suspended_rendering = false;
        } else if (cb->starts_resuming_rendering) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        if (cb->ends_suspended_rendering) {
            suspended_rendering = true;
            suspended_sig = cb->end_suspend_sig;
        }
        if (const VkResult sres = validate_and_collect_secondary_cbs(cb); sres != VK_SUCCESS) {
            return sres;
        }

        for (uint64_t sc_img_id : cb->touched_swapchain_image_ids) {
            if (!seen_sc_imgs.insert(sc_img_id).second) {
                continue;
            }
            const auto* b = table.find_swapchain_binding(sc_img_id);
            if (b == nullptr || b->vk_memory == VK_NULL_HANDLE || b->vk_image == VK_NULL_HANDLE) {
                return VK_ERROR_UNKNOWN;
            }
            out_km_mems.push_back(b->vk_memory);
            if (b->owned_by_external && already_acquired_in_call.insert(sc_img_id).second) {
                VkImageMemoryBarrier acq{};
                acq.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
                acq.srcAccessMask = 0u;
                acq.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
                acq.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
                acq.newLayout = VK_IMAGE_LAYOUT_GENERAL;
                acq.srcQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
                acq.dstQueueFamilyIndex = svc.graphics_queue_family;
                acq.image = b->vk_image;
                acq.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
                out_ext_acquire_barriers.push_back(acq);
            }
        }
    }
    if (suspended_rendering) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    return VK_SUCCESS;
}

[[nodiscard]] uint64_t max_inflight_cb_serial_for_submit(
    VulkanResourceTable& table,
    std::span<const uint64_t> primary_cb_ids) noexcept {
    uint64_t max_serial = 0ULL;
    auto consider_cb = [&](const VulkanResourceTable::CommandBufferEntry* cb) noexcept {
        if (cb == nullptr) {
            return;
        }
        const bool simultaneous = (cb->begin_flags & VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT) != 0u;
        const bool one_time = (cb->begin_flags & VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT) != 0u;
        if (!(simultaneous && !one_time) && cb->last_use_serial > max_serial) {
            max_serial = cb->last_use_serial;
        }
    };
    for (uint64_t cb_id : primary_cb_ids) {
        const auto* cb = table.find_command_buffer(cb_id);
        consider_cb(cb);
        if (cb != nullptr) {
            for (const auto& sec_ref : cb->executed_secondary_cbs) {
                consider_cb(table.find_command_buffer(sec_ref.cb_id));
            }
        }
    }
    return max_serial;
}

struct SubmitSemBatch {
    std::vector<std::pair<uint64_t, uint64_t>> waits; // (sem_id, value)
    std::vector<std::pair<uint64_t, uint64_t>> sigs;  // (sem_id, value)
};

struct SemStateDelta {
    uint64_t sem_id = 0ULL;
    SemaphoreSignalState prev{};
    SemaphoreSignalState next{};
};

[[nodiscard]] WaitVerdict evaluate_submit_semaphores(
    VulkanResourceTable& table,
    std::span<const SubmitSemBatch> batches,
    std::vector<SemStateDelta>& out_deltas) {
    out_deltas.clear();
    std::unordered_map<uint64_t, SemaphoreSignalState> initial_states;
    std::unordered_map<uint64_t, SemaphoreSignalState> working_states;

    auto lookup_state = [&](uint64_t sem_id) -> SemaphoreSignalState* {
        if (auto it = working_states.find(sem_id); it != working_states.end()) {
            return &it->second;
        }
        const auto* sem = table.find_semaphore(sem_id);
        if (sem == nullptr || sem->handle == VK_NULL_HANDLE) {
            return nullptr;
        }
        const SemaphoreSignalState s = sem->signal_state();
        initial_states.emplace(sem_id, s);
        auto [wit, _] = working_states.emplace(sem_id, s);
        return &wit->second;
    };

    bool any_park = false;
    for (const auto& batch : batches) {
        for (const auto& [sem_id, val] : batch.waits) {
            auto* st = lookup_state(sem_id);
            if (st == nullptr) {
                return WaitVerdict::Refuse;
            }
            const WaitVerdict v = judge_wait(*st, val);
            if (v == WaitVerdict::Refuse) {
                return WaitVerdict::Refuse;
            }
            if (v == WaitVerdict::Park) {
                any_park = true;
            } else if (!st->timeline) {
                // Binary wait consumes the pending signal.
                st->binary_signal_pending = false;
            }
        }
        for (const auto& [sem_id, val] : batch.sigs) {
            auto* st = lookup_state(sem_id);
            if (st == nullptr) {
                return WaitVerdict::Refuse;
            }
            if (!st->timeline) {
                if (st->binary_signal_pending) {
                    return WaitVerdict::Refuse;
                }
                st->binary_signal_pending = true;
            } else {
                if (val <= st->timeline_promised) {
                    return WaitVerdict::Refuse;
                }
                st->timeline_promised = val;
            }
        }
    }

    if (any_park) {
        return WaitVerdict::Park;
    }

    out_deltas.reserve(working_states.size());
    for (const auto& [sem_id, next_st] : working_states) {
        const SemaphoreSignalState& prev_st = initial_states.at(sem_id);
        if (prev_st.binary_signal_pending != next_st.binary_signal_pending ||
            prev_st.timeline_promised != next_st.timeline_promised) {
            out_deltas.push_back(SemStateDelta{sem_id, prev_st, next_st});
        }
    }
    return WaitVerdict::Ready;
}

void apply_semaphore_deltas(
    VulkanResourceTable& table,
    std::span<const SemStateDelta> deltas,
    bool commit) noexcept {
    for (const auto& d : deltas) {
        if (auto* sem = table.find_semaphore(d.sem_id)) {
            const SemaphoreSignalState& target = commit ? d.next : d.prev;
            sem->binary_signal_pending = target.binary_signal_pending;
            sem->timeline_promised = target.timeline_promised;
        }
    }
}

[[nodiscard]] VkResult handle_queue_submit_impl(
    VulkanResourceTable& table,
    std::unique_lock<std::mutex>& table_lock,
    VkWireReader& reader,
    uint64_t sync_id,
    bool from_drain,
    bool* out_still_parked);

[[nodiscard]] VkResult handle_queue_submit2_impl(
    VulkanResourceTable& table,
    std::unique_lock<std::mutex>& table_lock,
    VkWireReader& reader,
    uint64_t sync_id,
    bool from_drain,
    bool* out_still_parked);

} // namespace

uint32_t sanitize_guest_image_layout(uint32_t guest_layout) noexcept {
    if (guest_layout == kVkImageLayoutPresentSrcKhr ||
        guest_layout == kVkImageLayoutSharedPresentKhr) {
        return static_cast<uint32_t>(VK_IMAGE_LAYOUT_GENERAL);
    }
    return guest_layout;
}

VkResult handle_cmd_buffer_blob(
    VulkanResourceTable& table,
    std::unique_lock<std::mutex>& table_lock,
    VkWireReader& reader) {
    uint64_t cmd_buf_id = 0ULL;
    uint32_t begin_flags = 0u;
    uint32_t has_inheritance = 0u;
    if (!reader.read_pod(cmd_buf_id) || !reader.read_pod(begin_flags) ||
        !reader.read_pod(has_inheritance)) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    constexpr uint32_t kAllowedCbUsageFlags =
        VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT |
        VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT |
        VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT;
    if ((begin_flags & ~kAllowedCbUsageFlags) != 0u) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    auto* cb = table.find_command_buffer(cmd_buf_id);
    if (cb == nullptr || cb->handle == VK_NULL_HANDLE) {
        return VK_ERROR_UNKNOWN;
    }
    if (cb->level == VK_COMMAND_BUFFER_LEVEL_PRIMARY) {
        if ((begin_flags & VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT) != 0u) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        if ((begin_flags & VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT) != 0u &&
            (begin_flags & VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT) != 0u) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
    }
    const auto* pool = table.find_command_pool(cb->pool_id);
    if (pool == nullptr || pool->handle == VK_NULL_HANDLE) {
        return VK_ERROR_UNKNOWN;
    }
    if (table.services().physical_device != VK_NULL_HANDLE &&
        cb->begun_since_reset &&
        (pool->flags & VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT) == 0u) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (cb->last_use_serial > table.completed_serial()) {
        const VkResult wait_res = table.wait_for_serial_unlocked(table_lock, cb->last_use_serial);
        if (wait_res != VK_SUCCESS) {
            return wait_res;
        }
        cb = table.find_command_buffer(cmd_buf_id);
        if (cb == nullptr || cb->handle == VK_NULL_HANDLE) {
            return VK_ERROR_UNKNOWN;
        }
        pool = table.find_command_pool(cb->pool_id);
        if (pool == nullptr || pool->handle == VK_NULL_HANDLE) {
            return VK_ERROR_UNKNOWN;
        }
    }

    VkCommandBufferInheritanceInfo inh_info{};
    inh_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO;
    VkCommandBufferInheritanceRenderingInfo inh_ren_info{};
    inh_ren_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_RENDERING_INFO;
    std::vector<VkFormat> inh_color_fmts;
    RecordedResources inheritance_resources;

    bool inherited_dynamic_rendering = false;
    uint64_t inherited_rp_id = 0ULL;
    uint32_t inherited_subpass = 0u;
    uint64_t inherited_fb_id = 0ULL;
    uint32_t inherited_dyn_flags = 0u;
    uint32_t inherited_dyn_view_mask = 0u;
    std::vector<uint32_t> inherited_dyn_color_fmts;
    uint32_t inherited_dyn_depth_fmt = 0u;
    uint32_t inherited_dyn_stencil_fmt = 0u;
    uint32_t inherited_dyn_samples = 0u;
    const bool sec_rp_continue_flag =
        (cb->level == VK_COMMAND_BUFFER_LEVEL_SECONDARY) &&
        ((begin_flags & VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT) != 0u);
    if (sec_rp_continue_flag && has_inheritance == 0u) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (has_inheritance != 0u) {
        uint64_t rp_id = 0ULL;
        uint32_t subpass = 0u;
        uint64_t fb_id = 0ULL;
        uint32_t occ_enable = 0u;
        uint32_t query_flags = 0u;
        uint32_t pipe_stats = 0u;
        uint8_t has_ren_inh = 0u;
        if (!reader.read_pod(rp_id) || !reader.read_pod(subpass) || !reader.read_pod(fb_id) ||
            !reader.read_pod(occ_enable) || !reader.read_pod(query_flags) ||
            !reader.read_pod(pipe_stats) || !reader.read_pod(has_ren_inh)) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        inherited_dynamic_rendering = (has_ren_inh != 0u);
        const bool uses_render_pass = sec_rp_continue_flag && has_ren_inh == 0u;
        if (uses_render_pass) {
            if (rp_id == 0ULL) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            const auto* rp = table.find_render_pass(rp_id);
            if (rp == nullptr || rp->handle == VK_NULL_HANDLE) {
                return VK_ERROR_UNKNOWN;
            }
            if (subpass >= rp->subpass_count) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            inh_info.renderPass = rp->handle;
            inheritance_resources.try_emplace(rp_id, RecordedResource{RecordedResourceType::RenderPass});
            inherited_rp_id = rp_id;
            inherited_subpass = subpass;
        }
        if (uses_render_pass && fb_id != 0ULL) {
            const auto* fb = table.find_framebuffer(fb_id);
            if (fb == nullptr || fb->handle == VK_NULL_HANDLE) {
                return VK_ERROR_UNKNOWN;
            }
            if (fb->render_pass_id != rp_id) {
                const auto* rp = table.find_render_pass(rp_id);
                if (rp == nullptr || !rp->compat_sig || !fb->compat_sig ||
                    !(*rp->compat_sig == *fb->compat_sig)) {
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
            }
            inh_info.framebuffer = fb->handle;
            inheritance_resources.try_emplace(fb_id, RecordedResource{RecordedResourceType::Framebuffer});
            inherited_fb_id = fb_id;
        }
        if (cb->level == VK_COMMAND_BUFFER_LEVEL_SECONDARY) {
            const uint64_t feat = table.services().host_caps.feature_bits;
            const bool real_dev = (table.services().physical_device != VK_NULL_HANDLE);
            if (pipe_stats != 0u ||
                (occ_enable == 0u && query_flags != 0u) ||
                (query_flags & ~static_cast<uint32_t>(VK_QUERY_CONTROL_PRECISE_BIT)) != 0u) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            if (real_dev && occ_enable != 0u && (feat & kVkFeatInheritedQueries) == 0ULL) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            if (real_dev && query_flags != 0u && (feat & kVkFeatOcclusionQueryPrecise) == 0ULL) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
        }
        inh_info.subpass = subpass;
        inh_info.occlusionQueryEnable = (occ_enable != 0u) ? VK_TRUE : VK_FALSE;
        inh_info.queryFlags = static_cast<VkQueryControlFlags>(query_flags);
        inh_info.pipelineStatistics = static_cast<VkQueryPipelineStatisticFlags>(pipe_stats);

        if (has_ren_inh != 0u) {
            uint32_t ren_flags = 0u, view_mask = 0u, depth_fmt = 0u, stencil_fmt = 0u, samples = 1u;
            std::vector<uint32_t> fmts_u32;
            if (!reader.read_pod(ren_flags) || !reader.read_pod(view_mask) ||
                !reader.read_array(fmts_u32, 64u) || !reader.read_pod(depth_fmt) ||
                !reader.read_pod(stencil_fmt) || !reader.read_pod(samples)) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            if (sec_rp_continue_flag && !table.services().dynamic_rendering_enabled) {
                return VK_ERROR_EXTENSION_NOT_PRESENT;
            }
            const uint32_t max_color_atts =
                (table.services().has_device_limits && table.services().device_limits.maxColorAttachments > 0u)
                    ? table.services().device_limits.maxColorAttachments
                    : 8u;
            constexpr uint32_t kAllowedRenInhFlags =
                VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT |
                VK_RENDERING_SUSPENDING_BIT |
                VK_RENDERING_RESUMING_BIT;
            const bool depth_ok =
                (depth_fmt == 0u) || is_depth_only_vk_format(depth_fmt) ||
                is_depth_stencil_combined_vk_format(depth_fmt);
            const bool stencil_ok =
                (stencil_fmt == 0u) || is_stencil_only_vk_format(stencil_fmt) ||
                is_depth_stencil_combined_vk_format(stencil_fmt);
            if ((ren_flags & ~kAllowedRenInhFlags) != 0u || view_mask != 0u ||
                fmts_u32.size() > max_color_atts ||
                !depth_ok || !stencil_ok ||
                (depth_fmt != 0u && stencil_fmt != 0u && depth_fmt != stencil_fmt) ||
                (samples != 0u && ((samples & (samples - 1u)) != 0u || samples > 64u))) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            inh_color_fmts.reserve(fmts_u32.size());
            for (uint32_t f : fmts_u32) {
                if (f != 0u && (!is_valid_core_vk_format(f) || is_depth_or_stencil_vk_format(f))) {
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
                inh_color_fmts.push_back(static_cast<VkFormat>(f));
            }
            inh_ren_info.flags = static_cast<VkRenderingFlags>(ren_flags);
            inh_ren_info.viewMask = view_mask;
            inh_ren_info.colorAttachmentCount = static_cast<uint32_t>(inh_color_fmts.size());
            inh_ren_info.pColorAttachmentFormats = inh_color_fmts.empty() ? nullptr : inh_color_fmts.data();
            inh_ren_info.depthAttachmentFormat = static_cast<VkFormat>(depth_fmt);
            inh_ren_info.stencilAttachmentFormat = static_cast<VkFormat>(stencil_fmt);
            inh_ren_info.rasterizationSamples = static_cast<VkSampleCountFlagBits>(samples);
            inh_info.pNext = &inh_ren_info;
            inherited_dyn_flags = ren_flags;
            inherited_dyn_view_mask = view_mask;
            inherited_dyn_color_fmts = std::move(fmts_u32);
            inherited_dyn_depth_fmt = depth_fmt;
            inherited_dyn_stencil_fmt = stencil_fmt;
            inherited_dyn_samples = samples;
        }
    }

    uint32_t cmd_count = 0u;
    std::span<const uint8_t> cmd_stream;
    if (!reader.read_pod(cmd_count) || !reader.read_bytes(cmd_stream) ||
        !reader.at_end() || cmd_count > kMaxBlobCmdCount ||
        !recorded_resources_live(table, inheritance_resources)) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    const auto& svc = table.services();
    // Release any previous unsubmitted transient staging before overwriting this command buffer,
    // bump record_epoch, and invalidate any primary CBs that executed this secondary CB.
    ++cb->record_epoch;
    table.invalidate_primary_cbs_referencing(cmd_buf_id);
    cb->clear_recorded_metadata();
    cb->begin_flags = begin_flags;

    VkCommandBufferBeginInfo begin_info{};
    begin_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    begin_info.flags = static_cast<VkCommandBufferUsageFlags>(begin_flags);
    begin_info.pInheritanceInfo =
        (cb->level == VK_COMMAND_BUFFER_LEVEL_SECONDARY) ? &inh_info : nullptr;

    VkResult res = svc.vk->vkBeginCommandBuffer(cb->handle, &begin_info);
    if (res != VK_SUCCESS) {
        return res;
    }
    cb->begun_since_reset = true;

    auto staging_batch = std::make_shared<TransientStagingBatch>();
    staging_batch->device = svc.device;
    staging_batch->vk = svc.vk;
    staging_batch->counters = table.live_counters();

    CmdReplayState st{
        .table = table,
        .cmd_buf_id = cmd_buf_id,
        .cmd_level = cb->level,
        .cmd_buf = cb->handle,
        .staging = staging_batch,
        .touched_sc_set = {},
        .sc_exit_layouts = {},
        .cb_layouts = {},
        .executed_secondary_cbs = {},
        .exclusive_secondary_ids = {},
        .cb_event_state = {},
        .event_ops = {},
        .active_queries = {},
        .query_ops = {},
        .indirect_ops = {},
        .total_draw_vertices = 0ULL,
        .total_dispatch_workgroups = 0ULL,
        .resources = std::move(inheritance_resources),
        .recorded_clears = {},
        .cmd_index = 0u,
        .starts_resuming_rendering = false,
        .start_resume_sig = {},
        .record_state = {},
    };
    const bool inherited_rp = sec_rp_continue_flag;
    st.record_state.init(
        &table, &st.cb_layouts, svc.host_caps.max_vertex_input_bindings, inherited_rp, inherited_dynamic_rendering);
    if (inherited_rp) {
        if (inherited_dynamic_rendering) {
            st.record_state.active_color_attachment_count_known = true;
            st.record_state.active_color_attachment_count =
                static_cast<uint32_t>(inherited_dyn_color_fmts.size());
            st.record_state.active_dyn_flags = inherited_dyn_flags;
            st.record_state.active_dyn_view_mask = inherited_dyn_view_mask;
            st.record_state.active_dyn_color_formats = inherited_dyn_color_fmts;
            st.record_state.active_dyn_depth_format = inherited_dyn_depth_fmt;
            st.record_state.active_dyn_stencil_format = inherited_dyn_stencil_fmt;
            st.record_state.active_dyn_samples = inherited_dyn_samples;
        } else if (const auto* irp = table.find_render_pass(inherited_rp_id)) {
            st.record_state.active_rp_id = inherited_rp_id;
            st.record_state.active_rp_subpass_index = inherited_subpass;
            st.record_state.active_rp_subpass_count = irp->subpass_count;
            st.record_state.active_rp_compat_sig = irp->compat_sig;
            st.record_state.active_color_attachment_count_known = true;
            st.record_state.active_color_attachment_count =
                (inherited_subpass < irp->subpasses.size())
                    ? irp->subpasses[inherited_subpass].color_attachment_count
                    : 0u;
            st.record_state.active_rp_subpass_samples =
                (inherited_subpass < irp->subpasses.size())
                    ? irp->subpasses[inherited_subpass].sample_count
                    : 0u;
            if (inherited_fb_id != 0ULL) {
                if (const auto* ifb = table.find_framebuffer(inherited_fb_id)) {
                    st.record_state.active_render_area_known = true;
                    st.record_state.active_render_area = VkRect2D{{0, 0}, {ifb->width, ifb->height}};
                    st.record_state.active_rp_layers = (ifb->layers > 0u) ? ifb->layers : 1u;
                }
            }
        }
    }

    VkWireReader cmd_reader(cmd_stream);
    auto abort_recording = [&](VkResult err) -> VkResult {
        staging_batch->destroy();
        ++cb->record_epoch;
        cb->clear_recorded_metadata();
        if ((pool->flags & VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT) != 0u &&
            svc.vk->vkResetCommandBuffer != nullptr) {
            (void)svc.vk->vkResetCommandBuffer(cb->handle, 0u);
            cb->begun_since_reset = false;
        } else {
            if (svc.vk->vkCmdEndQuery != nullptr) {
                for (const auto& aq : st.active_queries) {
                    if (aq.in_render_pass && aq.handle != VK_NULL_HANDLE) {
                        svc.vk->vkCmdEndQuery(cb->handle, aq.handle, aq.query);
                    }
                }
            }
            if (st.record_state.in_render_pass && cb->level == VK_COMMAND_BUFFER_LEVEL_PRIMARY) {
                if (st.record_state.in_dynamic_rendering) {
                    if (auto end_ren = pick_fn(svc.vk->vkCmdEndRendering, svc.vk->vkCmdEndRenderingKHR)) {
                        end_ren(cb->handle);
                    }
                } else if (svc.vk->vkCmdEndRenderPass != nullptr) {
                    if (svc.vk->vkCmdNextSubpass != nullptr) {
                        while (st.record_state.active_rp_subpass_index + 1u < st.record_state.active_rp_subpass_count) {
                            svc.vk->vkCmdNextSubpass(cb->handle, VK_SUBPASS_CONTENTS_INLINE);
                            ++st.record_state.active_rp_subpass_index;
                        }
                    }
                    svc.vk->vkCmdEndRenderPass(cb->handle);
                }
                st.record_state.in_render_pass = false;
                st.record_state.in_dynamic_rendering = false;
            }
            if (svc.vk->vkCmdEndQuery != nullptr) {
                for (const auto& aq : st.active_queries) {
                    if (!aq.in_render_pass && aq.handle != VK_NULL_HANDLE) {
                        svc.vk->vkCmdEndQuery(cb->handle, aq.handle, aq.query);
                    }
                }
            }
            st.active_queries.clear();
            (void)svc.vk->vkEndCommandBuffer(cb->handle);
        }
        table.mark_protocol_violation();
        return err;
    };

    for (uint32_t i = 0u; i < cmd_count; ++i) {
        st.cmd_index = i;
        uint32_t cmd_op = 0u;
        if (!cmd_reader.read_pod(cmd_op) || !qiv_vk_opcode_is_valid(cmd_op)) {
            return abort_recording(VK_ERROR_INITIALIZATION_FAILED);
        }
        const VkResult step_res = replay_single_cmd(st, cmd_op, cmd_reader);
        if (step_res != VK_SUCCESS) {
            return abort_recording(step_res);
        }
    }
    if (!cmd_reader.at_end() || !st.active_queries.empty() ||
        (cb->level == VK_COMMAND_BUFFER_LEVEL_PRIMARY && st.record_state.in_render_pass)) {
        return abort_recording(VK_ERROR_INITIALIZATION_FAILED);
    }

    res = svc.vk->vkEndCommandBuffer(cb->handle);
    if (res != VK_SUCCESS) {
        staging_batch->destroy();
        cb->clear_recorded_metadata();
        return res;
    }

    cb->has_recorded_commands = true;
    cb->valid_executable = true;
    cb->inherited_dynamic_rendering = inherited_rp && inherited_dynamic_rendering;
    cb->starts_resuming_rendering = st.starts_resuming_rendering;
    cb->ends_suspended_rendering = st.record_state.rendering_suspended;
    cb->start_resume_sig = std::move(st.start_resume_sig);
    cb->end_suspend_sig = std::move(st.record_state.suspended_rendering_sig);
    cb->inherited_render_pass_id = inherited_rp ? inherited_rp_id : 0ULL;
    cb->inherited_subpass = inherited_rp ? inherited_subpass : 0u;
    cb->inherited_framebuffer_id = inherited_rp ? inherited_fb_id : 0ULL;
    cb->inherited_dyn_flags = inherited_rp ? inherited_dyn_flags : 0u;
    cb->inherited_dyn_view_mask = inherited_rp ? inherited_dyn_view_mask : 0u;
    cb->inherited_dyn_color_formats =
        inherited_rp ? std::move(inherited_dyn_color_fmts) : std::vector<uint32_t>{};
    cb->inherited_dyn_depth_format = inherited_rp ? inherited_dyn_depth_fmt : 0u;
    cb->inherited_dyn_stencil_format = inherited_rp ? inherited_dyn_stencil_fmt : 0u;
    cb->inherited_dyn_samples = inherited_rp ? inherited_dyn_samples : 0u;
    cb->recorded_clears = st.recorded_clears;
    cb->touched_swapchain_image_ids.assign(st.touched_sc_set.begin(), st.touched_sc_set.end());
    cb->swapchain_exit_layouts = std::move(st.sc_exit_layouts);
    cb->image_layout_first_required = std::move(st.cb_layouts.first_required);
    cb->image_layout_exit = std::move(st.cb_layouts.current);
    cb->executed_secondary_cbs = std::move(st.executed_secondary_cbs);
    cb->event_ops = std::move(st.event_ops);
    cb->query_ops = std::move(st.query_ops);
    cb->indirect_ops = std::move(st.indirect_ops);
    cb->total_draw_vertices = st.total_draw_vertices;
    cb->total_dispatch_workgroups = st.total_dispatch_workgroups;
    cb->resources = std::move(st.resources);
    if (!staging_batch->allocs.empty()) {
        cb->recorded_staging = std::move(staging_batch);
    }
    return VK_SUCCESS;
}

namespace {

VkResult handle_queue_submit_impl(
    VulkanResourceTable& table,
    std::unique_lock<std::mutex>& table_lock,
    VkWireReader& reader,
    uint64_t sync_id,
    bool from_drain,
    bool* out_still_parked) {
    if (out_still_parked != nullptr) {
        *out_still_parked = false;
    }
    const std::span<const uint8_t> raw_payload = reader.remaining_span();
    const VkWireReader initial_reader = reader;
    for (int attempt = 0; attempt < 2; ++attempt) {
        reader = initial_reader;
        uint32_t submit_count = 0u;
        uint64_t fence_id = 0ULL;
        if (!reader.read_pod(submit_count) || !reader.read_pod(fence_id) ||
            submit_count > kMaxSubmitsPerCall) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        if (fence_id != 0ULL) {
            const auto* fe = table.find_fence(fence_id);
            if (fe == nullptr || fe->handle == VK_NULL_HANDLE) {
                return VK_ERROR_UNKNOWN;
            }
            if (fe->submitted || fe->signaled || (!from_drain && table.has_parked_fence(fence_id))) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
        }

        const auto& svc = table.services();
        const auto* vk = svc.vk;

        auto cleanup_job = std::make_shared<TransientCmdCleanupJob>();
        cleanup_job->device = svc.device;
        cleanup_job->pool = svc.transient_cmd_pool;
        cleanup_job->pool_mutex = svc.transient_cmd_pool_mutex;
        cleanup_job->vk = vk;
        cleanup_job->counters = table.live_counters();

        std::deque<std::vector<VkSemaphore>> wait_sems_arena;
        std::deque<std::vector<VkPipelineStageFlags>> wait_stages_arena;
        std::deque<std::vector<uint64_t>> cb_ids_arena;
        std::deque<std::vector<VkImageMemoryBarrier>> ext_acquires_arena;
        std::deque<std::vector<VkCommandBuffer>> cmd_bufs_arena;
        std::deque<std::vector<VkSemaphore>> sig_sems_arena;
        std::deque<std::vector<uint64_t>> wait_vals_arena;
        std::deque<std::vector<uint64_t>> sig_vals_arena;
        std::deque<VkTimelineSemaphoreSubmitInfo> tl_arena;
#ifdef _WIN32
        std::deque<KeyedMutexChainStorage> km_arena;
#endif

        std::vector<VkSubmitInfo> submits;
        submits.reserve(submit_count);
        std::vector<SubmitSemBatch> sem_batches;
        sem_batches.reserve(submit_count);
        std::vector<uint64_t> all_cb_ids;
        std::vector<uint64_t> all_sem_ids;
        std::unordered_set<uint64_t> already_acquired_in_call;
        std::unordered_set<uint64_t> exclusive_cb_ids;

        for (uint32_t i = 0u; i < submit_count; ++i) {
            std::vector<uint64_t> wait_sem_ids;
            std::vector<uint32_t> wait_stage_u32;
            auto& cb_ids = cb_ids_arena.emplace_back();
            std::vector<uint64_t> sig_sem_ids;
            uint8_t has_timeline = 0u;
            if (!reader.read_array(wait_sem_ids, kMaxWireArray) ||
                !reader.read_array(wait_stage_u32, kMaxWireArray) ||
                !reader.read_array(cb_ids, kMaxWireArray) ||
                !reader.read_array(sig_sem_ids, kMaxWireArray) ||
                !reader.read_pod(has_timeline) ||
                wait_sem_ids.size() != wait_stage_u32.size()) {
                cleanup_job->release_resources();
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            auto& w_vals = wait_vals_arena.emplace_back();
            auto& s_vals = sig_vals_arena.emplace_back();
            if (has_timeline != 0u) {
                if (!reader.read_array(w_vals, kMaxWireArray) ||
                    !reader.read_array(s_vals, kMaxWireArray) ||
                    w_vals.size() != wait_sem_ids.size() ||
                    s_vals.size() != sig_sem_ids.size()) {
                    cleanup_job->release_resources();
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
            }

            SubmitSemBatch sem_batch{};
            sem_batch.waits.reserve(wait_sem_ids.size());
            sem_batch.sigs.reserve(sig_sem_ids.size());

            auto& w_sems = wait_sems_arena.emplace_back();
            auto& w_stages = wait_stages_arena.emplace_back();
            w_sems.reserve(wait_sem_ids.size());
            w_stages.reserve(wait_stage_u32.size());
            for (size_t k = 0u; k < wait_sem_ids.size(); ++k) {
                const auto* s = table.find_semaphore(wait_sem_ids[k]);
                if (s == nullptr || s->handle == VK_NULL_HANDLE) {
                    cleanup_job->release_resources();
                    return VK_ERROR_UNKNOWN;
                }
                if (s->is_timeline && has_timeline == 0u) {
                    cleanup_job->release_resources();
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
                if (!validate_stage_access_v1(wait_stage_u32[k], 0u, svc) ||
                    (wait_stage_u32[k] & VK_PIPELINE_STAGE_HOST_BIT) != 0u) {
                    cleanup_job->release_resources();
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
                const uint64_t wval = (has_timeline != 0u) ? w_vals[k] : 0ULL;
                sem_batch.waits.emplace_back(wait_sem_ids[k], wval);
                w_sems.push_back(s->handle);
                w_stages.push_back(static_cast<VkPipelineStageFlags>(wait_stage_u32[k]));
                all_sem_ids.push_back(wait_sem_ids[k]);
            }

            auto& s_sems = sig_sems_arena.emplace_back();
            s_sems.reserve(sig_sem_ids.size());
            for (size_t k = 0u; k < sig_sem_ids.size(); ++k) {
                const uint64_t id = sig_sem_ids[k];
                const auto* s = table.find_semaphore(id);
                if (s == nullptr || s->handle == VK_NULL_HANDLE) {
                    cleanup_job->release_resources();
                    return VK_ERROR_UNKNOWN;
                }
                if (s->is_timeline && has_timeline == 0u) {
                    cleanup_job->release_resources();
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
                const uint64_t sval = (has_timeline != 0u) ? s_vals[k] : 0ULL;
                sem_batch.sigs.emplace_back(id, sval);
                s_sems.push_back(s->handle);
                all_sem_ids.push_back(id);
            }
            sem_batches.push_back(std::move(sem_batch));

            std::vector<VkDeviceMemory> km_mems;
            auto& ext_acquires = ext_acquires_arena.emplace_back();
            const VkResult meta_res = collect_cb_batch_metadata(
                table, cb_ids, cleanup_job, already_acquired_in_call, exclusive_cb_ids, km_mems, ext_acquires);
            if (meta_res != VK_SUCCESS) {
                cleanup_job->release_resources();
                return meta_res;
            }
            for (uint64_t id : cb_ids) {
                all_cb_ids.push_back(id);
            }

            VkSubmitInfo si{};
            si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
            void** pnext_tail = const_cast<void**>(&si.pNext);
            if (has_timeline != 0u) {
                auto& tl = tl_arena.emplace_back();
                tl.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
                tl.waitSemaphoreValueCount = static_cast<uint32_t>(w_vals.size());
                tl.pWaitSemaphoreValues = w_vals.empty() ? nullptr : w_vals.data();
                tl.signalSemaphoreValueCount = static_cast<uint32_t>(s_vals.size());
                tl.pSignalSemaphoreValues = s_vals.empty() ? nullptr : s_vals.data();
                *pnext_tail = &tl;
                pnext_tail = const_cast<void**>(&tl.pNext);
            }
#ifdef _WIN32
            if (!km_mems.empty()) {
                auto& km = km_arena.emplace_back();
                km.build(km_mems);
                *pnext_tail = &km.info;
                pnext_tail = const_cast<void**>(&km.info.pNext);
            }
#endif
            *pnext_tail = nullptr;

            si.waitSemaphoreCount = static_cast<uint32_t>(w_sems.size());
            si.pWaitSemaphores = w_sems.empty() ? nullptr : w_sems.data();
            si.pWaitDstStageMask = w_stages.empty() ? nullptr : w_stages.data();
            si.signalSemaphoreCount = static_cast<uint32_t>(s_sems.size());
            si.pSignalSemaphores = s_sems.empty() ? nullptr : s_sems.data();
            submits.push_back(si);
        }
        if (!reader.at_end()) {
            cleanup_job->release_resources();
            return VK_ERROR_INITIALIZATION_FAILED;
        }

        // If earlier submissions on this session are already parked, queue behind them in FIFO order.
        if (!from_drain && !table.parked_submits().empty()) {
            cleanup_job->release_resources();
            if (table.parked_submits().size() >= VulkanResourceTable::kMaxParkedSubmits) {
                return VK_ERROR_OUT_OF_HOST_MEMORY;
            }
            table.parked_submits().push_back(VulkanResourceTable::ParkedSubmit{
                .opcode = QIV_VK_OP_vkQueueSubmit,
                .sync_id = sync_id,
                .fence_id = fence_id,
                .payload = std::vector<uint8_t>(raw_payload.begin(), raw_payload.end()),
            });
            return VK_SUCCESS;
        }

        std::vector<SemStateDelta> sem_deltas;
        const WaitVerdict verdict = evaluate_submit_semaphores(table, sem_batches, sem_deltas);
        if (verdict == WaitVerdict::Refuse) {
            cleanup_job->release_resources();
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        if (verdict == WaitVerdict::Park) {
            cleanup_job->release_resources();
            if (from_drain) {
                if (out_still_parked != nullptr) {
                    *out_still_parked = true;
                }
                return VK_SUCCESS;
            }
            if (table.parked_submits().size() >= VulkanResourceTable::kMaxParkedSubmits) {
                return VK_ERROR_OUT_OF_HOST_MEMORY;
            }
            table.parked_submits().push_back(VulkanResourceTable::ParkedSubmit{
                .opcode = QIV_VK_OP_vkQueueSubmit,
                .sync_id = sync_id,
                .fence_id = fence_id,
                .payload = std::vector<uint8_t>(raw_payload.begin(), raw_payload.end()),
            });
            return VK_SUCCESS;
        }

        const uint64_t inflight_cb_serial = max_inflight_cb_serial_for_submit(table, all_cb_ids);
        if (inflight_cb_serial > table.completed_serial()) {
            cleanup_job->release_resources();
            const VkResult wait_res = table.wait_for_serial_unlocked(table_lock, inflight_cb_serial);
            if (wait_res != VK_SUCCESS) {
                return wait_res;
            }
            continue;
        }

        // Now that the submit is ready to reach the host queue, record any external-acquire barriers.
        for (uint32_t i = 0u; i < submit_count; ++i) {
            const auto& cb_ids = cb_ids_arena[i];
            const auto& ext_acquires = ext_acquires_arena[i];
            auto& vk_cbs = cmd_bufs_arena.emplace_back();
            vk_cbs.reserve(cb_ids.size() + (ext_acquires.empty() ? 0u : 1u));
            if (!ext_acquires.empty()) {
                VkCommandBuffer acq_cb = VK_NULL_HANDLE;
                const VkResult ar = allocate_and_record_swapchain_barrier_cb(
                    svc,
                    table.live_counters(),
                    ext_acquires,
                    VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                    VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                    acq_cb);
                if (ar != VK_SUCCESS) {
                    cleanup_job->release_resources();
                    return ar;
                }
                cleanup_job->transient_cmd_bufs.push_back(acq_cb);
                vk_cbs.push_back(acq_cb);
            }
            for (uint64_t id : cb_ids) {
                vk_cbs.push_back(table.find_command_buffer(id)->handle);
            }
            submits[i].commandBufferCount = static_cast<uint32_t>(vk_cbs.size());
            submits[i].pCommandBuffers = vk_cbs.empty() ? nullptr : vk_cbs.data();
        }

        apply_semaphore_deltas(table, sem_deltas, true);
        const VkResult exec_res = execute_queue_submits_with_sync(
            table,
            fence_id,
            sync_id,
            all_cb_ids,
            all_sem_ids,
            cleanup_job,
            [&](VkFence f) {
                return vk->vkQueueSubmit(
                    svc.queue, static_cast<uint32_t>(submits.size()),
                    submits.empty() ? nullptr : submits.data(), f);
            },
            [&](VkFence f) {
                return vk->vkQueueSubmit(svc.queue, 0u, nullptr, f);
            });
        if (exec_res != VK_SUCCESS) {
            apply_semaphore_deltas(table, sem_deltas, false);
        }
        return exec_res;
    }
    return VK_ERROR_DEVICE_LOST;
}

VkResult handle_queue_submit2_impl(
    VulkanResourceTable& table,
    std::unique_lock<std::mutex>& table_lock,
    VkWireReader& reader,
    uint64_t sync_id,
    bool from_drain,
    bool* out_still_parked) {
    if (out_still_parked != nullptr) {
        *out_still_parked = false;
    }
    const auto& svc = table.services();
    const auto* vk = svc.vk;
    auto submit2_fn = pick_fn(vk->vkQueueSubmit2, vk->vkQueueSubmit2KHR);
    if (submit2_fn == nullptr) {
        return VK_ERROR_EXTENSION_NOT_PRESENT;
    }

    const std::span<const uint8_t> raw_payload = reader.remaining_span();
    const VkWireReader initial_reader = reader;
    for (int attempt = 0; attempt < 2; ++attempt) {
        reader = initial_reader;
        uint32_t submit_count = 0u;
        uint64_t fence_id = 0ULL;
        if (!reader.read_pod(submit_count) || !reader.read_pod(fence_id) ||
            submit_count > kMaxSubmitsPerCall) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        if (fence_id != 0ULL) {
            const auto* fe = table.find_fence(fence_id);
            if (fe == nullptr || fe->handle == VK_NULL_HANDLE) {
                return VK_ERROR_UNKNOWN;
            }
            if (fe->submitted || fe->signaled || (!from_drain && table.has_parked_fence(fence_id))) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
        }

        auto cleanup_job = std::make_shared<TransientCmdCleanupJob>();
        cleanup_job->device = svc.device;
        cleanup_job->pool = svc.transient_cmd_pool;
        cleanup_job->pool_mutex = svc.transient_cmd_pool_mutex;
        cleanup_job->vk = vk;
        cleanup_job->counters = table.live_counters();

        std::deque<std::vector<VkSemaphoreSubmitInfo>> waits_arena;
        std::deque<std::vector<vk_wire::WireCommandBufferSubmitInfo>> wire_cbs_arena;
        std::deque<std::vector<VkImageMemoryBarrier>> ext_acquires_arena;
        std::deque<std::vector<VkCommandBufferSubmitInfo>> cbs_arena;
        std::deque<std::vector<VkSemaphoreSubmitInfo>> sigs_arena;
#ifdef _WIN32
        std::deque<KeyedMutexChainStorage> km_arena;
#endif

        std::vector<VkSubmitInfo2> submits;
        submits.reserve(submit_count);
        std::vector<SubmitSemBatch> sem_batches;
        sem_batches.reserve(submit_count);
        std::vector<uint64_t> all_cb_ids;
        std::vector<uint64_t> all_sem_ids;
        std::unordered_set<uint64_t> already_acquired_in_call;
        std::unordered_set<uint64_t> exclusive_cb_ids;

        auto convert_sem_infos = [&](const std::vector<vk_wire::WireSemaphoreSubmitInfo>& src,
                                     std::vector<VkSemaphoreSubmitInfo>& dst,
                                     std::vector<std::pair<uint64_t, uint64_t>>& dst_pairs) -> VkResult {
            dst.reserve(src.size());
            dst_pairs.reserve(src.size());
            for (const auto& ws : src) {
                const auto* s = table.find_semaphore(ws.semaphore_id);
                if (s == nullptr || s->handle == VK_NULL_HANDLE) {
                    return VK_ERROR_UNKNOWN;
                }
                if (!validate_stage_access_v2(ws.stage_mask, 0ULL, svc) ||
                    (ws.stage_mask & VK_PIPELINE_STAGE_2_HOST_BIT) != 0ULL ||
                    ws.device_index != 0u) {
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
                VkSemaphoreSubmitInfo info{};
                info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
                info.semaphore = s->handle;
                info.value = ws.value;
                info.stageMask = static_cast<VkPipelineStageFlags2>(ws.stage_mask);
                info.deviceIndex = ws.device_index;
                dst.push_back(info);
                dst_pairs.emplace_back(ws.semaphore_id, ws.value);
                all_sem_ids.push_back(ws.semaphore_id);
            }
            return VK_SUCCESS;
        };

        for (uint32_t i = 0u; i < submit_count; ++i) {
            uint32_t flags = 0u;
            std::vector<vk_wire::WireSemaphoreSubmitInfo> w_waits;
            auto& w_cbs = wire_cbs_arena.emplace_back();
            std::vector<vk_wire::WireSemaphoreSubmitInfo> w_sigs;
            if (!reader.read_pod(flags) || flags != 0u ||
                !reader.read_array(w_waits, kMaxWireArray) ||
                !reader.read_array(w_cbs, kMaxWireArray) ||
                !reader.read_array(w_sigs, kMaxWireArray)) {
                cleanup_job->release_resources();
                return VK_ERROR_INITIALIZATION_FAILED;
            }

            SubmitSemBatch sem_batch{};
            auto& waits = waits_arena.emplace_back();
            if (const VkResult wr = convert_sem_infos(w_waits, waits, sem_batch.waits); wr != VK_SUCCESS) {
                cleanup_job->release_resources();
                return wr;
            }
            auto& sigs = sigs_arena.emplace_back();
            if (const VkResult sr = convert_sem_infos(w_sigs, sigs, sem_batch.sigs); sr != VK_SUCCESS) {
                cleanup_job->release_resources();
                return sr;
            }
            sem_batches.push_back(std::move(sem_batch));

            std::vector<uint64_t> cb_ids;
            cb_ids.reserve(w_cbs.size());
            for (const auto& wc : w_cbs) {
                if ((wc.device_mask & ~1u) != 0u) {
                    cleanup_job->release_resources();
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
                cb_ids.push_back(wc.cmd_buf_id);
            }

            std::vector<VkDeviceMemory> km_mems;
            auto& ext_acquires = ext_acquires_arena.emplace_back();
            const VkResult meta_res = collect_cb_batch_metadata(
                table, cb_ids, cleanup_job, already_acquired_in_call, exclusive_cb_ids, km_mems, ext_acquires);
            if (meta_res != VK_SUCCESS) {
                cleanup_job->release_resources();
                return meta_res;
            }
            for (uint64_t id : cb_ids) {
                all_cb_ids.push_back(id);
            }

            VkSubmitInfo2 si{};
            si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2;
#ifdef _WIN32
            if (!km_mems.empty()) {
                auto& km = km_arena.emplace_back();
                km.build(km_mems);
                si.pNext = &km.info;
            }
#endif
            si.flags = static_cast<VkSubmitFlags>(flags);
            si.waitSemaphoreInfoCount = static_cast<uint32_t>(waits.size());
            si.pWaitSemaphoreInfos = waits.empty() ? nullptr : waits.data();
            si.signalSemaphoreInfoCount = static_cast<uint32_t>(sigs.size());
            si.pSignalSemaphoreInfos = sigs.empty() ? nullptr : sigs.data();
            submits.push_back(si);
        }
        if (!reader.at_end()) {
            cleanup_job->release_resources();
            return VK_ERROR_INITIALIZATION_FAILED;
        }

        if (!from_drain && !table.parked_submits().empty()) {
            cleanup_job->release_resources();
            if (table.parked_submits().size() >= VulkanResourceTable::kMaxParkedSubmits) {
                return VK_ERROR_OUT_OF_HOST_MEMORY;
            }
            table.parked_submits().push_back(VulkanResourceTable::ParkedSubmit{
                .opcode = QIV_VK_OP_vkQueueSubmit2,
                .sync_id = sync_id,
                .fence_id = fence_id,
                .payload = std::vector<uint8_t>(raw_payload.begin(), raw_payload.end()),
            });
            return VK_SUCCESS;
        }

        std::vector<SemStateDelta> sem_deltas;
        const WaitVerdict verdict = evaluate_submit_semaphores(table, sem_batches, sem_deltas);
        if (verdict == WaitVerdict::Refuse) {
            cleanup_job->release_resources();
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        if (verdict == WaitVerdict::Park) {
            cleanup_job->release_resources();
            if (from_drain) {
                if (out_still_parked != nullptr) {
                    *out_still_parked = true;
                }
                return VK_SUCCESS;
            }
            if (table.parked_submits().size() >= VulkanResourceTable::kMaxParkedSubmits) {
                return VK_ERROR_OUT_OF_HOST_MEMORY;
            }
            table.parked_submits().push_back(VulkanResourceTable::ParkedSubmit{
                .opcode = QIV_VK_OP_vkQueueSubmit2,
                .sync_id = sync_id,
                .fence_id = fence_id,
                .payload = std::vector<uint8_t>(raw_payload.begin(), raw_payload.end()),
            });
            return VK_SUCCESS;
        }

        const uint64_t inflight_cb_serial = max_inflight_cb_serial_for_submit(table, all_cb_ids);
        if (inflight_cb_serial > table.completed_serial()) {
            cleanup_job->release_resources();
            const VkResult wait_res = table.wait_for_serial_unlocked(table_lock, inflight_cb_serial);
            if (wait_res != VK_SUCCESS) {
                return wait_res;
            }
            continue;
        }

        for (uint32_t i = 0u; i < submit_count; ++i) {
            const auto& w_cbs = wire_cbs_arena[i];
            const auto& ext_acquires = ext_acquires_arena[i];
            auto& vk_cbs = cbs_arena.emplace_back();
            vk_cbs.reserve(w_cbs.size() + (ext_acquires.empty() ? 0u : 1u));
            if (!ext_acquires.empty()) {
                VkCommandBuffer acq_cb = VK_NULL_HANDLE;
                const VkResult ar = allocate_and_record_swapchain_barrier_cb(
                    svc,
                    table.live_counters(),
                    ext_acquires,
                    VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                    VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                    acq_cb);
                if (ar != VK_SUCCESS) {
                    cleanup_job->release_resources();
                    return ar;
                }
                cleanup_job->transient_cmd_bufs.push_back(acq_cb);
                VkCommandBufferSubmitInfo cbi{};
                cbi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO;
                cbi.commandBuffer = acq_cb;
                cbi.deviceMask = 0u;
                vk_cbs.push_back(cbi);
            }
            for (const auto& wc : w_cbs) {
                VkCommandBufferSubmitInfo cbi{};
                cbi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO;
                cbi.commandBuffer = table.find_command_buffer(wc.cmd_buf_id)->handle;
                cbi.deviceMask = wc.device_mask;
                vk_cbs.push_back(cbi);
            }
            submits[i].commandBufferInfoCount = static_cast<uint32_t>(vk_cbs.size());
            submits[i].pCommandBufferInfos = vk_cbs.empty() ? nullptr : vk_cbs.data();
        }

        apply_semaphore_deltas(table, sem_deltas, true);
        const VkResult exec_res = execute_queue_submits_with_sync(
            table,
            fence_id,
            sync_id,
            all_cb_ids,
            all_sem_ids,
            cleanup_job,
            [&](VkFence f) {
                return submit2_fn(
                    svc.queue, static_cast<uint32_t>(submits.size()),
                    submits.empty() ? nullptr : submits.data(), f);
            },
            [&](VkFence f) {
                return submit2_fn(svc.queue, 0u, nullptr, f);
            });
        if (exec_res != VK_SUCCESS) {
            apply_semaphore_deltas(table, sem_deltas, false);
        }
        return exec_res;
    }
    return VK_ERROR_DEVICE_LOST;
}

} // namespace

VkResult handle_queue_submit(
    VulkanResourceTable& table,
    std::unique_lock<std::mutex>& table_lock,
    VkWireReader& reader,
    uint64_t sync_id) {
    return handle_queue_submit_impl(table, table_lock, reader, sync_id, false, nullptr);
}

VkResult handle_queue_submit2(
    VulkanResourceTable& table,
    std::unique_lock<std::mutex>& table_lock,
    VkWireReader& reader,
    uint64_t sync_id) {
    return handle_queue_submit2_impl(table, table_lock, reader, sync_id, false, nullptr);
}

VkResult drain_parked_submits(
    VulkanResourceTable& table,
    std::unique_lock<std::mutex>& table_lock) {
    while (!table.parked_submits().empty()) {
        const auto front = table.parked_submits().front();
        VkWireReader r(front.payload);
        bool still_parked = false;
        VkResult res = VK_ERROR_INITIALIZATION_FAILED;
        if (front.opcode == QIV_VK_OP_vkQueueSubmit) {
            res = handle_queue_submit_impl(table, table_lock, r, front.sync_id, true, &still_parked);
        } else if (front.opcode == QIV_VK_OP_vkQueueSubmit2) {
            res = handle_queue_submit2_impl(table, table_lock, r, front.sync_id, true, &still_parked);
        }
        if (still_parked) {
            return VK_SUCCESS;
        }
        if (!table.parked_submits().empty()) {
            table.parked_submits().pop_front();
        }
        if (res != VK_SUCCESS) {
            table.clear_parked_submits();
            return res;
        }
    }
    return VK_SUCCESS;
}

VkResult handle_signal_release_android_image(
    VulkanResourceTable& table,
    std::unique_lock<std::mutex>& table_lock,
    VkWireReader& reader,
    uint64_t sync_id) {
#ifndef _WIN32
    (void)table;
    (void)table_lock;
    (void)reader;
    (void)sync_id;
    return VK_ERROR_EXTENSION_NOT_PRESENT;
#else
    uint64_t image_id = 0ULL;
    std::vector<uint64_t> wait_sem_ids;
    if (!reader.read_pod(image_id) || !reader.read_array(wait_sem_ids, 256u) ||
        !reader.at_end()) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    auto* binding = table.find_swapchain_binding_mut(image_id);
    if (binding == nullptr || binding->vk_image == VK_NULL_HANDLE ||
        binding->vk_memory == VK_NULL_HANDLE) {
        return VK_ERROR_UNKNOWN;
    }
    const auto& svc = table.services();
    const auto* vk = svc.vk;
    if (svc.angle_backend == nullptr || binding->angle_cb_id == 0u ||
        svc.transient_cmd_pool == VK_NULL_HANDLE || svc.sync_thread == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    std::vector<VkSemaphore> wait_sems;
    std::vector<VkPipelineStageFlags> wait_stages;
    std::unordered_set<uint64_t> seen_wait_sems;
    wait_sems.reserve(wait_sem_ids.size());
    wait_stages.reserve(wait_sem_ids.size());
    for (uint64_t sid : wait_sem_ids) {
        const auto* sem = table.find_semaphore(sid);
        if (sem == nullptr || sem->handle == VK_NULL_HANDLE) {
            return VK_ERROR_UNKNOWN;
        }
        if (sem->is_timeline || !seen_wait_sems.insert(sid).second ||
            judge_wait(sem->signal_state(), 0ULL) != WaitVerdict::Ready) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        wait_sems.push_back(sem->handle);
        wait_stages.push_back(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    }

    const uint64_t ticket = svc.angle_backend->mark_color_buffer_vk_copy_pending(binding->angle_cb_id);
    if (ticket == 0ULL) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    auto ticket_settled = std::make_shared<std::atomic<bool>>(false);
    binding->pending_copy_ticket = ticket;
    binding->ticket_settled = ticket_settled;

    auto release_ticket_on_fail = [&]() {
        if (!ticket_settled->exchange(true, std::memory_order_acq_rel)) {
            svc.angle_backend->complete_color_buffer_vk_copy(binding->angle_cb_id, ticket, false);
        }
        binding->pending_copy_ticket = 0ULL;
    };

    std::array<VkImageMemoryBarrier, 1> rel_barriers{};
    uint32_t barrier_count = 0u;
    if (!binding->owned_by_external) {
        auto& rb = rel_barriers[0];
        rb.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        rb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
        rb.dstAccessMask = 0u;
        rb.oldLayout = static_cast<VkImageLayout>(sanitize_guest_image_layout(binding->current_layout));
        rb.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        rb.srcQueueFamilyIndex = svc.graphics_queue_family;
        rb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
        rb.image = binding->vk_image;
        rb.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
        barrier_count = 1u;
    }

    VkCommandBuffer rel_cb = VK_NULL_HANDLE;
    const VkResult cb_res = allocate_and_record_swapchain_barrier_cb(
        svc,
        table.live_counters(),
        std::span<const VkImageMemoryBarrier>(rel_barriers.data(), barrier_count),
        VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
        VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
        rel_cb);
    if (cb_res != VK_SUCCESS) {
        release_ticket_on_fail();
        return cb_res;
    }

    auto cleanup_job = std::make_shared<TransientCmdCleanupJob>();
    cleanup_job->device = svc.device;
    cleanup_job->pool = svc.transient_cmd_pool;
    cleanup_job->pool_mutex = svc.transient_cmd_pool_mutex;
    cleanup_job->vk = vk;
    cleanup_job->counters = table.live_counters();
    cleanup_job->transient_cmd_bufs.push_back(rel_cb);

    cleanup_job->completion_fence_budget.emplace(table.live_counters(), 1u);
    if (!*cleanup_job->completion_fence_budget) {
        cleanup_job->release_resources();
        release_ticket_on_fail();
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }

    VkFence comp_fence = VK_NULL_HANDLE;
    VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, 0u};
    const VkResult fres = vk->vkCreateFence(svc.device, &fci, nullptr, &comp_fence);
    if (fres != VK_SUCCESS || comp_fence == VK_NULL_HANDLE) {
        cleanup_job->release_resources();
        release_ticket_on_fail();
        return (fres != VK_SUCCESS) ? fres : VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    if (svc.live_vk_handles != nullptr) {
        svc.live_vk_handles->fetch_add(1u, std::memory_order_relaxed);
    }

    KeyedMutexChainStorage km{};
    const std::array<VkDeviceMemory, 1> mems = {binding->vk_memory};
    km.build(mems);

    VkSubmitInfo si{};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.pNext = &km.info;
    si.waitSemaphoreCount = static_cast<uint32_t>(wait_sems.size());
    si.pWaitSemaphores = wait_sems.empty() ? nullptr : wait_sems.data();
    si.pWaitDstStageMask = wait_stages.empty() ? nullptr : wait_stages.data();
    si.commandBufferCount = 1u;
    si.pCommandBuffers = &rel_cb;

    AngleBackend* const angle = svc.angle_backend;
    const uint32_t cb_id = binding->angle_cb_id;
    const Microsoft::WRL::ComPtr<ID3D11Texture2D> d3d_tex = binding->d3d_texture;
    const Microsoft::WRL::ComPtr<IDXGIKeyedMutex> keyed_mutex = binding->keyed_mutex;

    for (uint64_t sid : wait_sem_ids) {
        if (auto* sem = table.find_semaphore(sid)) {
            sem->binary_signal_pending = false;
        }
    }

    VkResult submit_res = VK_SUCCESS;
    uint64_t serial = 0ULL;
    {
        std::unique_lock<std::mutex> q_lock;
        if (svc.queue_mutex != nullptr) {
            q_lock = std::unique_lock<std::mutex>(*svc.queue_mutex);
        }
        const uint64_t fence_raw = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(comp_fence));
        const bool accepted = svc.sync_thread->submit_fence(
            {fence_raw, sync_id, 0ULL, true},
            [&](VulkanSyncThread::FenceSubmission& completion) {
                submit_res = vk->vkQueueSubmit(svc.queue, 1u, &si, comp_fence);
                if (submit_res != VK_SUCCESS) {
                    return false;
                }
                if (svc.vk_submissions_count != nullptr) {
                    svc.vk_submissions_count->fetch_add(1ULL, std::memory_order_relaxed);
                }
                serial = (svc.next_sync_serial != nullptr)
                             ? svc.next_sync_serial->fetch_add(1ULL, std::memory_order_relaxed)
                             : svc.sync_thread->submitted_serial() + 1ULL;
                completion.serial = serial;
                return true;
            },
            [cleanup_job, angle, cb_id, d3d_tex, keyed_mutex, ticket, ticket_settled]() {
                cleanup_job->release_resources();
                if (!ticket_settled->exchange(true, std::memory_order_acq_rel)) {
                    (void)angle->copy_vulkan_shared_to_color_buffer(
                        cb_id, d3d_tex.Get(), keyed_mutex.Get(), ticket);
                }
            },
            [cleanup_job, angle, cb_id, ticket, ticket_settled]() {
                cleanup_job->release_resources();
                if (!ticket_settled->exchange(true, std::memory_order_acq_rel)) {
                    angle->complete_color_buffer_vk_copy(cb_id, ticket, false);
                }
            });
        if (!accepted) {
            submit_res = VK_ERROR_OUT_OF_HOST_MEMORY;
        }
    }

    if (submit_res != VK_SUCCESS) {
        for (uint64_t sid : wait_sem_ids) {
            if (auto* sem = table.find_semaphore(sid)) {
                sem->binary_signal_pending = true;
            }
        }
        if (comp_fence != VK_NULL_HANDLE) {
            vk->vkDestroyFence(svc.device, comp_fence, nullptr);
            if (svc.live_vk_handles != nullptr) {
                svc.live_vk_handles->fetch_sub(1u, std::memory_order_relaxed);
            }
        }
        cleanup_job->release_resources();
        release_ticket_on_fail();
        return submit_res;
    }

    binding->owned_by_external = true;
    binding->current_layout = static_cast<uint32_t>(VK_IMAGE_LAYOUT_GENERAL);

    if (serial > binding->last_submit_serial) {
        binding->last_submit_serial = serial;
    }
    table.note_sync_serial(serial);
    if (serial > 0ULL) {
        stamp_image_and_parent(table, image_id, serial);
        for (uint64_t sid : wait_sem_ids) {
            touch_last_use(table.find_semaphore(sid), serial);
        }
    }

    // Wait on the Vulkan app's own ASG worker thread (abortable 20 ms slices up to 2,000 ms,
    // releasing table.mutex() so destroy_all() or direct table callers never stall behind it)
    // until VulkanSyncThread completes the GPU-to-GPU shared-texture copy into AngleBackend's
    // ColorBuffer, so SurfaceFlinger's shared RenderThread never stalls on a slow Vulkan client.
    constexpr uint32_t kReleaseWaitSliceMs = 20u;
    constexpr uint32_t kReleaseMaxSlices = 100u; // 2,000 ms bounded wait
    bool copy_done = false;
    {
        ScopedTableUnlockForWait unlock_for_wait(table_lock);
        for (uint32_t slice = 0u;
             slice < kReleaseMaxSlices && !copy_done && !table.abort_requested() &&
                 !table.is_destroyed() && !table.protocol_violated();
             ++slice) {
            copy_done = angle->wait_color_buffer_vk_copy(cb_id, kReleaseWaitSliceMs);
        }
    }
    if (table.abort_requested() || table.is_destroyed() || table.protocol_violated()) {
        return VK_ERROR_DEVICE_LOST;
    }
    if (!copy_done) {
        if (auto* cur_binding = table.find_swapchain_binding_mut(image_id)) {
            table.settle_swapchain_copy(*cur_binding);
        }
        return VK_TIMEOUT;
    }
    if (!angle->consume_color_buffer_vk_copy_ok(cb_id)) {
        return VK_ERROR_DEVICE_LOST;
    }
    return VK_SUCCESS;
#endif
}

VkResult handle_acquire_android_image(
    VulkanResourceTable& table,
    std::unique_lock<std::mutex>& table_lock,
    VkWireReader& reader,
    uint64_t sync_id) {
#ifndef _WIN32
    (void)table;
    (void)table_lock;
    (void)reader;
    (void)sync_id;
    return VK_ERROR_EXTENSION_NOT_PRESENT;
#else
    uint64_t image_id = 0ULL;
    uint64_t sem_id = 0ULL;
    uint64_t fence_id = 0ULL;
    if (!reader.read_pod(image_id) || !reader.read_pod(sem_id) || !reader.read_pod(fence_id) ||
        !reader.at_end()) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    auto* binding = table.find_swapchain_binding_mut(image_id);
    if (binding == nullptr || binding->vk_image == VK_NULL_HANDLE ||
        binding->vk_memory == VK_NULL_HANDLE) {
        return VK_ERROR_UNKNOWN;
    }

    VkSemaphore signal_sem = VK_NULL_HANDLE;
    if (sem_id != 0ULL) {
        const auto* sem = table.find_semaphore(sem_id);
        if (sem == nullptr || sem->handle == VK_NULL_HANDLE) {
            return VK_ERROR_UNKNOWN;
        }
        if (sem->is_timeline || sem->binary_signal_pending) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        signal_sem = sem->handle;
    }
    if (fence_id != 0ULL) {
        const auto* f = table.find_fence(fence_id);
        if (f == nullptr || f->handle == VK_NULL_HANDLE) {
            return VK_ERROR_UNKNOWN;
        }
    }

    const auto& svc = table.services();
    const auto* vk = svc.vk;
    if (svc.sync_thread == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    // Wait for any in-flight D3D11 shared copy on AngleBackend in bounded slices without holding
    // table.mutex() so SIGKILL abort / destroy_all() never hangs or blocks direct table callers.
    if (svc.angle_backend != nullptr && binding->angle_cb_id != 0u) {
        AngleBackend* const angle = svc.angle_backend;
        const uint32_t cb_id = binding->angle_cb_id;
        constexpr uint32_t kTotalWaitSlices = 40u; // 40 * 50 ms = 2000 ms
        bool copy_ready = false;
        {
            ScopedTableUnlockForWait unlock_for_wait(table_lock);
            for (uint32_t s = 0u; s < kTotalWaitSlices && !table.abort_requested() &&
                 !table.is_destroyed() && !table.protocol_violated(); ++s) {
                if (angle->wait_color_buffer_vk_copy(cb_id, 50u)) {
                    copy_ready = true;
                    break;
                }
            }
        }
        if (table.abort_requested() || table.is_destroyed() || table.protocol_violated()) {
            return VK_ERROR_DEVICE_LOST;
        }
        if (!copy_ready) {
            if (auto* cur_binding = table.find_swapchain_binding_mut(image_id)) {
                table.settle_swapchain_copy(*cur_binding);
            }
            return VK_TIMEOUT;
        }

        // Re-lookup table entries after re-acquiring table.mutex() across the wait.
        binding = table.find_swapchain_binding_mut(image_id);
        if (binding == nullptr || binding->vk_image == VK_NULL_HANDLE ||
            binding->vk_memory == VK_NULL_HANDLE) {
            return VK_ERROR_UNKNOWN;
        }
        signal_sem = VK_NULL_HANDLE;
        if (sem_id != 0ULL) {
            const auto* sem = table.find_semaphore(sem_id);
            if (sem == nullptr || sem->handle == VK_NULL_HANDLE) {
                return VK_ERROR_UNKNOWN;
            }
            if (sem->is_timeline || sem->binary_signal_pending) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            signal_sem = sem->handle;
        }
        if (fence_id != 0ULL) {
            const auto* f = table.find_fence(fence_id);
            if (f == nullptr || f->handle == VK_NULL_HANDLE) {
                return VK_ERROR_UNKNOWN;
            }
        }
    }

    std::array<VkImageMemoryBarrier, 1> acq_barriers{};
    uint32_t barrier_count = 0u;
    VkPipelineStageFlags src_stage = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
    VkPipelineStageFlags dst_stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    if (binding->owned_by_external) {
        auto& ab = acq_barriers[0];
        ab.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        ab.srcAccessMask = 0u;
        ab.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        ab.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        ab.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        ab.srcQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
        ab.dstQueueFamilyIndex = svc.graphics_queue_family;
        ab.image = binding->vk_image;
        ab.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
        barrier_count = 1u;
    } else if (binding->current_layout == static_cast<uint32_t>(VK_IMAGE_LAYOUT_UNDEFINED)) {
        auto& ab = acq_barriers[0];
        ab.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        ab.srcAccessMask = 0u;
        ab.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        ab.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        ab.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        ab.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        ab.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        ab.image = binding->vk_image;
        ab.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
        barrier_count = 1u;
    }

    VkCommandBuffer acq_cb = VK_NULL_HANDLE;
    const VkResult cb_res = allocate_and_record_swapchain_barrier_cb(
        svc,
        table.live_counters(),
        std::span<const VkImageMemoryBarrier>(acq_barriers.data(), barrier_count),
        src_stage,
        dst_stage,
        acq_cb);
    if (cb_res != VK_SUCCESS) {
        return cb_res;
    }

    auto cleanup_job = std::make_shared<TransientCmdCleanupJob>();
    cleanup_job->device = svc.device;
    cleanup_job->pool = svc.transient_cmd_pool;
    cleanup_job->pool_mutex = svc.transient_cmd_pool_mutex;
    cleanup_job->vk = vk;
    cleanup_job->counters = table.live_counters();
    cleanup_job->transient_cmd_bufs.push_back(acq_cb);

    KeyedMutexChainStorage km{};
    const std::array<VkDeviceMemory, 1> mems = {binding->vk_memory};
    km.build(mems);

    VkSubmitInfo si{};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.pNext = &km.info;
    si.commandBufferCount = 1u;
    si.pCommandBuffers = &acq_cb;
    if (signal_sem != VK_NULL_HANDLE) {
        si.signalSemaphoreCount = 1u;
        si.pSignalSemaphores = &signal_sem;
    }

    std::vector<uint64_t> acq_sem_ids;
    if (sem_id != 0ULL) {
        acq_sem_ids.push_back(sem_id);
        if (auto* sem = table.find_semaphore(sem_id)) {
            sem->binary_signal_pending = true;
        }
    }
    const VkResult exec_res = execute_queue_submits_with_sync(
        table,
        fence_id,
        sync_id,
        {},
        acq_sem_ids,
        cleanup_job,
        [&](VkFence f) {
            return vk->vkQueueSubmit(svc.queue, 1u, &si, f);
        },
        [&](VkFence f) {
            return vk->vkQueueSubmit(svc.queue, 0u, nullptr, f);
        });
    if (exec_res != VK_SUCCESS && sem_id != 0ULL) {
        if (auto* sem = table.find_semaphore(sem_id)) {
            sem->binary_signal_pending = false;
        }
    }
    if (exec_res == VK_SUCCESS) {
        binding->owned_by_external = false;
        binding->current_layout = static_cast<uint32_t>(VK_IMAGE_LAYOUT_GENERAL);
        if (table.last_sync_serial() > binding->last_submit_serial) {
            binding->last_submit_serial = table.last_sync_serial();
        }
        if (table.last_sync_serial() > 0ULL) {
            stamp_image_and_parent(table, image_id, table.last_sync_serial());
        }
    }
    return exec_res;
#endif
}

} // namespace qiv::gfx

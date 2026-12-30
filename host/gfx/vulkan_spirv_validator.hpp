// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <array>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace qiv::gfx {

inline constexpr size_t kMaxGuestSpirvBytes = 4u * 1024u * 1024u;
inline constexpr size_t kMaxGuestSpirvWords = kMaxGuestSpirvBytes / sizeof(uint32_t);
inline constexpr uint32_t kMaxGuestSpirvIdBound = 65536u;

enum class SpirvResourceKind : uint8_t {
    Unknown = 0u,
    Sampler = 1u,
    CombinedImageSampler = 2u,
    SampledImage = 3u,
    StorageImage = 4u,
    InputAttachment = 5u,
    UniformTexelBuffer = 6u,
    StorageTexelBuffer = 7u,
    UniformBuffer = 8u,
    StorageBuffer = 9u,
};

struct SpirvDescriptorBindingUse {
    uint32_t set = 0u;
    uint32_t binding = 0u;
    bool has_image_type = false;
    bool forbids_unnormalized_sampler = false;
    uint8_t image_dim = 0u;     // SpvDim: 0=1D, 1=2D, 2=3D, 3=Cube, 4=Rect, 5=Buffer, 6=SubpassData
    uint8_t image_arrayed = 0u; // 0 or 1
    uint8_t image_ms = 0u;      // 0 or 1
    SpirvResourceKind resource_kind = SpirvResourceKind::Unknown;
    [[nodiscard]] auto operator<=>(const SpirvDescriptorBindingUse&) const = default;
};

struct SpirvInterfaceVar {
    bool is_output = false;            // false = Input, true = Output
    bool is_patch = false;             // OpDecorate Patch (tessellation per-patch)
    uint32_t location = 0u;
    uint32_t component = 0u;
    uint32_t consumed_locations = 1u;  // >= 1
    uint32_t last_loc_components = 4u; // 1..4 components occupied in last location
    uint8_t first_loc_comp_mask = 0xFu;
    uint8_t last_loc_comp_mask = 0xFu;
    bool is_64bit_vec3 = false;
    uint8_t numeric_class = 0u;        // 0=unknown/struct, 1=f16, 2=f32, 3=f64, 4=i8, 5=i16, 6=i32, 7=i64
    bool is_signed = false;            // true for OpTypeInt Signedness == 1
    bool has_index = false;
    uint32_t blend_index = 0u;         // OpDecorate Index (dual-source blend)
};

struct SpirvEntryPointUse {
    uint32_t stage_bit = 0u; // VkShaderStageFlagBits
    std::string name;
    std::vector<uint32_t> used_descriptor_sets; // sorted, unique descriptor set indices
    std::vector<SpirvDescriptorBindingUse> used_bindings; // sorted, unique (set, binding) pairs
    std::vector<SpirvInterfaceVar> interface_vars;
    uint32_t input_builtin_components = 0u;
    uint32_t output_builtin_components = 0u;
    uint32_t clip_distance_count = 0u;
    uint32_t cull_distance_count = 0u;
    bool has_invalid_interface_decor = false;
    bool uses_push_constants = false;
    bool writes_point_size = false;
    bool has_local_size = false;
    std::array<uint32_t, 3> local_size{0u, 0u, 0u}; // LocalSize / LocalSizeId / BuiltIn WorkgroupSize
    std::array<bool, 3> local_size_is_spec{false, false, false};
    std::array<uint32_t, 3> local_size_spec_id{0u, 0u, 0u};
};

struct SpirvStaticUse {
    std::vector<SpirvEntryPointUse> entry_points;
    std::vector<uint32_t> capabilities; // sorted, unique SpvCapability values from OpCapability
    std::vector<std::string> extensions; // sorted, unique OpExtension names
    std::vector<std::string> ext_inst_imports; // sorted, unique OpExtInstImport names
    bool has_unsupported_execution_model = false;
    bool has_invalid_interface_decor = false;

    [[nodiscard]] const SpirvEntryPointUse* find(uint32_t stage_bit, std::string_view name) const noexcept {
        for (const auto& ep : entry_points) {
            if (ep.stage_bit == stage_bit && ep.name == name) {
                return &ep;
            }
        }
        return nullptr;
    }
};

struct SpirvValidationResult {
    bool valid = false;
    std::string diagnostic;
    SpirvStaticUse static_use;
};

// Validates untrusted guest SPIR-V bytecode against Vulkan 1.x rules with strict universal
// resource limits via Khronos SPIRV-Tools (spvValidateWithOptions) before host driver compilation.
[[nodiscard]] SpirvValidationResult validate_guest_spirv(
    std::span<const uint32_t> words,
    uint32_t target_vk_api_version,
    bool allow_bda = false) noexcept;

} // namespace qiv::gfx

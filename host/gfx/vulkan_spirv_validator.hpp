// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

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

struct SpirvEntryPointUse {
    uint32_t stage_bit = 0u; // VkShaderStageFlagBits
    std::string name;
    std::vector<uint32_t> used_descriptor_sets; // sorted, unique descriptor set indices
};

struct SpirvStaticUse {
    std::vector<SpirvEntryPointUse> entry_points;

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
    uint32_t target_vk_api_version) noexcept;

} // namespace qiv::gfx

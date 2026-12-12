// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "gfx/vulkan_spirv_validator.hpp"

#include <spirv-tools/libspirv.h>

namespace qiv::gfx {

namespace {

constexpr uint32_t kSpirvMagicNumber = 0x07230203u;
constexpr uint32_t kVkApi11 = (1u << 22u) | (1u << 12u);
constexpr uint32_t kVkApi12 = (1u << 22u) | (2u << 12u);
constexpr uint32_t kVkApi13 = (1u << 22u) | (3u << 12u);

constexpr uint32_t kLimitMaxControlFlowNestingDepth = 64u;
constexpr uint32_t kLimitMaxStructDepth = 32u;
constexpr uint32_t kLimitMaxStructMembers = 1024u;
constexpr uint32_t kLimitMaxLocalVariables = 8192u;
constexpr uint32_t kLimitMaxGlobalVariables = 8192u;
constexpr uint32_t kLimitMaxSwitchBranches = 1024u;
constexpr uint32_t kLimitMaxFunctionArgs = 128u;
constexpr uint32_t kLimitMaxAccessChainIndexes = 64u;

[[nodiscard]] spv_target_env select_spv_env(uint32_t vk_api_version) noexcept {
    if (vk_api_version >= kVkApi13) {
        return SPV_ENV_VULKAN_1_3;
    }
    if (vk_api_version >= kVkApi12) {
        return SPV_ENV_VULKAN_1_2;
    }
    if (vk_api_version >= kVkApi11) {
        return SPV_ENV_VULKAN_1_1;
    }
    return SPV_ENV_VULKAN_1_0;
}

struct SpvContextGuard {
    spv_context ctx = nullptr;
    explicit SpvContextGuard(spv_context c) noexcept : ctx(c) {}
    ~SpvContextGuard() noexcept {
        if (ctx != nullptr) {
            spvContextDestroy(ctx);
        }
    }
    SpvContextGuard(const SpvContextGuard&) = delete;
    SpvContextGuard& operator=(const SpvContextGuard&) = delete;
};

struct SpvOptionsGuard {
    spv_validator_options opts = nullptr;
    explicit SpvOptionsGuard(spv_validator_options o) noexcept : opts(o) {}
    ~SpvOptionsGuard() noexcept {
        if (opts != nullptr) {
            spvValidatorOptionsDestroy(opts);
        }
    }
    SpvOptionsGuard(const SpvOptionsGuard&) = delete;
    SpvOptionsGuard& operator=(const SpvOptionsGuard&) = delete;
};

} // namespace

SpirvValidationResult validate_guest_spirv(
    std::span<const uint32_t> words,
    uint32_t target_vk_api_version) noexcept {
    SpirvValidationResult out{};
    try {
        if (words.size() < 5u) {
            out.diagnostic = "SPIR-V module shorter than 5-word header";
            return out;
        }
        if (words.size() > kMaxGuestSpirvWords) {
            out.diagnostic = "SPIR-V module exceeds 4 MiB host safety limit";
            return out;
        }
        if (words[0] != kSpirvMagicNumber) {
            out.diagnostic = "Invalid SPIR-V magic number";
            return out;
        }
        if (words[3] == 0u || words[3] > kMaxGuestSpirvIdBound) {
            out.diagnostic = "SPIR-V ID bound out of allowed range (1..65536)";
            return out;
        }

        const SpvContextGuard ctx{spvContextCreate(select_spv_env(target_vk_api_version))};
        if (ctx.ctx == nullptr) {
            out.diagnostic = "spvContextCreate failed";
            return out;
        }
        const SpvOptionsGuard opts{spvValidatorOptionsCreate()};
        if (opts.opts == nullptr) {
            out.diagnostic = "spvValidatorOptionsCreate failed";
            return out;
        }

        spvValidatorOptionsSetUniversalLimit(
            opts.opts, spv_validator_limit_max_id_bound, kMaxGuestSpirvIdBound);
        spvValidatorOptionsSetUniversalLimit(
            opts.opts, spv_validator_limit_max_control_flow_nesting_depth, kLimitMaxControlFlowNestingDepth);
        spvValidatorOptionsSetUniversalLimit(
            opts.opts, spv_validator_limit_max_struct_depth, kLimitMaxStructDepth);
        spvValidatorOptionsSetUniversalLimit(
            opts.opts, spv_validator_limit_max_struct_members, kLimitMaxStructMembers);
        spvValidatorOptionsSetUniversalLimit(
            opts.opts, spv_validator_limit_max_local_variables, kLimitMaxLocalVariables);
        spvValidatorOptionsSetUniversalLimit(
            opts.opts, spv_validator_limit_max_global_variables, kLimitMaxGlobalVariables);
        spvValidatorOptionsSetUniversalLimit(
            opts.opts, spv_validator_limit_max_switch_branches, kLimitMaxSwitchBranches);
        spvValidatorOptionsSetUniversalLimit(
            opts.opts, spv_validator_limit_max_function_args, kLimitMaxFunctionArgs);
        spvValidatorOptionsSetUniversalLimit(
            opts.opts, spv_validator_limit_max_access_chain_indexes, kLimitMaxAccessChainIndexes);

        spv_const_binary_t binary{words.data(), words.size()};

        spv_diagnostic diag = nullptr;
        const spv_result_t status = spvValidateWithOptions(ctx.ctx, opts.opts, &binary, &diag);
        if (diag != nullptr) {
            if (diag->error != nullptr) {
                out.diagnostic = diag->error;
            }
            spvDiagnosticDestroy(diag);
        }
        out.valid = (status == SPV_SUCCESS);
        if (!out.valid && out.diagnostic.empty()) {
            out.diagnostic = "SPIRV-Tools validation rejected module";
        }
    } catch (...) {
        out.valid = false;
        out.diagnostic = "Unexpected exception during SPIR-V validation";
    }
    return out;
}

} // namespace qiv::gfx

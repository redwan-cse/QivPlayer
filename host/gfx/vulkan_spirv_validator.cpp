// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "gfx/vulkan_spirv_validator.hpp"

#include <spirv-tools/libspirv.h>

#include <algorithm>
#include <queue>
#include <unordered_map>
#include <unordered_set>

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

constexpr uint16_t kSpvOpEntryPoint = 15u;
constexpr uint16_t kSpvOpFunction = 54u;
constexpr uint16_t kSpvOpFunctionEnd = 56u;
constexpr uint16_t kSpvOpFunctionCall = 57u;
constexpr uint16_t kSpvOpDecorate = 71u;
constexpr uint16_t kSpvOpGroupDecorate = 74u;
constexpr uint32_t kSpvDecorationDescriptorSet = 34u;

[[nodiscard]] uint32_t vk_stage_bit_for_execution_model(uint32_t exec_model) noexcept {
    switch (exec_model) {
        case 0u: return 0x00000001u; // VK_SHADER_STAGE_VERTEX_BIT
        case 1u: return 0x00000002u; // VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT
        case 2u: return 0x00000004u; // VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT
        case 3u: return 0x00000008u; // VK_SHADER_STAGE_GEOMETRY_BIT
        case 4u: return 0x00000010u; // VK_SHADER_STAGE_FRAGMENT_BIT
        case 5u: return 0x00000020u; // VK_SHADER_STAGE_COMPUTE_BIT
        default: return 0u;
    }
}

struct SpirvStaticUseCollector {
    struct RawEntryPoint {
        uint32_t exec_model = 0u;
        uint32_t func_id = 0u;
        std::string name;
    };

    std::unordered_map<uint32_t, uint32_t> direct_set_decor;
    std::unordered_map<uint32_t, std::vector<uint32_t>> group_members;
    std::vector<RawEntryPoint> raw_entries;
    std::unordered_map<uint32_t, std::vector<uint32_t>> func_calls;
    std::unordered_map<uint32_t, std::vector<uint32_t>> func_refs;
    uint32_t current_func = 0u;
};

spv_result_t on_spirv_instruction(void* user_data, const spv_parsed_instruction_t* inst) {
    if (user_data == nullptr || inst == nullptr || inst->words == nullptr) {
        return SPV_ERROR_INTERNAL;
    }
    auto* c = static_cast<SpirvStaticUseCollector*>(user_data);
    try {
        switch (inst->opcode) {
            case kSpvOpDecorate:
                if (inst->num_words >= 4u && inst->words[2] == kSpvDecorationDescriptorSet) {
                    c->direct_set_decor[inst->words[1]] = inst->words[3];
                }
                break;
            case kSpvOpGroupDecorate:
                if (inst->num_words >= 3u) {
                    auto& members = c->group_members[inst->words[1]];
                    for (uint16_t i = 2u; i < inst->num_words; ++i) {
                        members.push_back(inst->words[i]);
                    }
                }
                break;
            case kSpvOpEntryPoint:
                if (inst->num_words >= 4u && inst->num_operands >= 3u && inst->operands != nullptr) {
                    const auto& name_op = inst->operands[2];
                    if (name_op.type == SPV_OPERAND_TYPE_LITERAL_STRING &&
                        static_cast<uint32_t>(name_op.offset) + static_cast<uint32_t>(name_op.num_words) <=
                            inst->num_words) {
                        const char* raw = reinterpret_cast<const char*>(inst->words + name_op.offset);
                        const size_t max_bytes = static_cast<size_t>(name_op.num_words) * sizeof(uint32_t);
                        size_t len = 0u;
                        while (len < max_bytes && raw[len] != '\0') {
                            ++len;
                        }
                        c->raw_entries.push_back(SpirvStaticUseCollector::RawEntryPoint{
                            .exec_model = inst->words[1],
                            .func_id = inst->words[2],
                            .name = std::string(raw, len),
                        });
                    }
                }
                break;
            case kSpvOpFunction:
                c->current_func = inst->result_id;
                break;
            case kSpvOpFunctionEnd:
                c->current_func = 0u;
                break;
            default:
                break;
        }

        if (c->current_func != 0u) {
            if (inst->opcode == kSpvOpFunctionCall && inst->num_words >= 4u) {
                c->func_calls[c->current_func].push_back(inst->words[3]);
            }
            if (inst->operands != nullptr) {
                auto& refs = c->func_refs[c->current_func];
                for (uint16_t i = 0u; i < inst->num_operands; ++i) {
                    const auto& op = inst->operands[i];
                    if (op.type == SPV_OPERAND_TYPE_ID && op.num_words == 1u && op.offset < inst->num_words) {
                        refs.push_back(inst->words[op.offset]);
                    }
                }
            }
        }
        return SPV_SUCCESS;
    } catch (...) {
        return SPV_ERROR_INTERNAL;
    }
}

[[nodiscard]] bool extract_spirv_static_use(
    spv_const_context ctx,
    std::span<const uint32_t> words,
    SpirvStaticUse& out_use,
    std::string& out_diag) {
    SpirvStaticUseCollector col{};
    spv_diagnostic parse_diag = nullptr;
    const spv_result_t prs = spvBinaryParse(
        ctx, &col, words.data(), words.size(), nullptr, &on_spirv_instruction, &parse_diag);
    if (parse_diag != nullptr) {
        if (prs != SPV_SUCCESS && parse_diag->error != nullptr) {
            out_diag = parse_diag->error;
        }
        spvDiagnosticDestroy(parse_diag);
    }
    if (prs != SPV_SUCCESS) {
        if (out_diag.empty()) {
            out_diag = "SPIRV-Tools binary parse failed";
        }
        return false;
    }

    // Resolve OpDecorate + OpGroupDecorate into variable_id -> descriptor_set_index.
    std::unordered_map<uint32_t, uint32_t> var_to_set = col.direct_set_decor;
    if (!col.group_members.empty()) {
        std::queue<uint32_t> q;
        std::unordered_set<uint32_t> seen_groups;
        for (const auto& [gid, set_idx] : col.direct_set_decor) {
            (void)set_idx;
            if (col.group_members.contains(gid) && seen_groups.insert(gid).second) {
                q.push(gid);
            }
        }
        while (!q.empty()) {
            const uint32_t gid = q.front();
            q.pop();
            const uint32_t set_idx = var_to_set[gid];
            const auto mit = col.group_members.find(gid);
            if (mit == col.group_members.end()) {
                continue;
            }
            for (uint32_t member : mit->second) {
                var_to_set.try_emplace(member, set_idx);
                if (col.group_members.contains(member) && seen_groups.insert(member).second) {
                    q.push(member);
                }
            }
        }
    }

    out_use.entry_points.clear();
    out_use.entry_points.reserve(col.raw_entries.size());
    for (const auto& ep : col.raw_entries) {
        std::unordered_set<uint32_t> visited_funcs;
        std::queue<uint32_t> work;
        if (visited_funcs.insert(ep.func_id).second) {
            work.push(ep.func_id);
        }
        std::vector<uint32_t> used_sets;
        while (!work.empty()) {
            const uint32_t fid = work.front();
            work.pop();
            if (const auto rit = col.func_refs.find(fid); rit != col.func_refs.end()) {
                for (uint32_t ref_id : rit->second) {
                    if (const auto sit = var_to_set.find(ref_id); sit != var_to_set.end()) {
                        used_sets.push_back(sit->second);
                    }
                }
            }
            if (const auto cit = col.func_calls.find(fid); cit != col.func_calls.end()) {
                for (uint32_t callee : cit->second) {
                    if (visited_funcs.insert(callee).second) {
                        work.push(callee);
                    }
                }
            }
        }
        std::sort(used_sets.begin(), used_sets.end());
        used_sets.erase(std::unique(used_sets.begin(), used_sets.end()), used_sets.end());
        out_use.entry_points.push_back(SpirvEntryPointUse{
            .stage_bit = vk_stage_bit_for_execution_model(ep.exec_model),
            .name = ep.name,
            .used_descriptor_sets = std::move(used_sets),
        });
    }
    return true;
}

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
        if (out.valid && !extract_spirv_static_use(ctx.ctx, words, out.static_use, out.diagnostic)) {
            out.valid = false;
        }
    } catch (...) {
        out.valid = false;
        out.diagnostic = "Unexpected exception during SPIR-V validation";
    }
    return out;
}

} // namespace qiv::gfx

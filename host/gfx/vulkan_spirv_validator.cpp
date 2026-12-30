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

constexpr uint16_t kSpvOpExtension = 10u;
constexpr uint16_t kSpvOpExtInstImport = 11u;
constexpr uint16_t kSpvOpEntryPoint = 15u;
constexpr uint16_t kSpvOpExecutionMode = 16u;
constexpr uint16_t kSpvOpCapability = 17u;
constexpr uint16_t kSpvOpTypeBool = 20u;
constexpr uint16_t kSpvOpTypeInt = 21u;
constexpr uint16_t kSpvOpTypeFloat = 22u;
constexpr uint16_t kSpvOpTypeVector = 23u;
constexpr uint16_t kSpvOpTypeMatrix = 24u;
constexpr uint16_t kSpvOpTypeImage = 25u;
constexpr uint16_t kSpvOpTypeSampler = 26u;
constexpr uint16_t kSpvOpTypeSampledImage = 27u;
constexpr uint16_t kSpvOpTypeArray = 28u;
constexpr uint16_t kSpvOpTypeRuntimeArray = 29u;
constexpr uint16_t kSpvOpTypeStruct = 30u;
constexpr uint16_t kSpvOpTypePointer = 32u;
constexpr uint16_t kSpvOpConstant = 43u;
constexpr uint16_t kSpvOpConstantComposite = 44u;
constexpr uint16_t kSpvOpConstantNull = 46u;
constexpr uint16_t kSpvOpSpecConstant = 50u;
constexpr uint16_t kSpvOpSpecConstantComposite = 51u;
constexpr uint16_t kSpvOpFunction = 54u;
constexpr uint16_t kSpvOpFunctionParameter = 55u;
constexpr uint16_t kSpvOpFunctionEnd = 56u;
constexpr uint16_t kSpvOpFunctionCall = 57u;
constexpr uint16_t kSpvOpVariable = 59u;
constexpr uint16_t kSpvOpLoad = 61u;
constexpr uint16_t kSpvOpStore = 62u;
constexpr uint16_t kSpvOpCopyMemory = 63u;
constexpr uint16_t kSpvOpCopyMemorySized = 64u;
constexpr uint16_t kSpvOpAccessChain = 65u;
constexpr uint16_t kSpvOpInBoundsAccessChain = 66u;
constexpr uint16_t kSpvOpPtrAccessChain = 67u;
constexpr uint16_t kSpvOpInBoundsPtrAccessChain = 70u;
constexpr uint16_t kSpvOpDecorate = 71u;
constexpr uint16_t kSpvOpMemberDecorate = 72u;
constexpr uint16_t kSpvOpGroupDecorate = 74u;
constexpr uint16_t kSpvOpCopyObject = 83u;
constexpr uint16_t kSpvOpSampledImage = 86u;

[[nodiscard]] constexpr bool is_unnorm_forbidden_sample_op(uint16_t op) noexcept {
    // OpImageSampleImplicitLod(87), OpImageSampleDref*(89..90), OpImageSampleProj*(91..94),
    // OpImageSparseSampleImplicitLod(305), OpImageSparseSampleDref*(307..308), OpImageSparseSampleProj*(309..312).
    return op == 87u || (op >= 89u && op <= 94u) || op == 305u || (op >= 307u && op <= 312u);
}
constexpr uint16_t kSpvOpExecutionModeId = 331u;
constexpr uint32_t kSpvExecutionModeLocalSize = 17u;
constexpr uint32_t kSpvExecutionModeLocalSizeId = 38u;
constexpr uint32_t kSpvStorageClassInput = 1u;
constexpr uint32_t kSpvStorageClassUniform = 2u;
constexpr uint32_t kSpvStorageClassOutput = 3u;
constexpr uint32_t kSpvStorageClassPushConstant = 9u;
constexpr uint32_t kSpvStorageClassStorageBuffer = 12u;
constexpr uint32_t kSpvDecorationSpecId = 1u;
constexpr uint32_t kSpvDecorationBufferBlock = 3u;
constexpr uint32_t kSpvDecorationBuiltIn = 11u;
constexpr uint32_t kSpvDecorationPatch = 14u;
constexpr uint32_t kSpvDecorationLocation = 30u;
constexpr uint32_t kSpvDecorationComponent = 31u;
constexpr uint32_t kSpvDecorationIndex = 32u;
constexpr uint32_t kSpvBuiltInPosition = 0u;
constexpr uint32_t kSpvBuiltInPointSize = 1u;
constexpr uint32_t kSpvBuiltInClipDistance = 3u;
constexpr uint32_t kSpvBuiltInCullDistance = 4u;
constexpr uint32_t kSpvBuiltInPrimitiveId = 7u;
constexpr uint32_t kSpvBuiltInLayer = 9u;
constexpr uint32_t kSpvBuiltInViewportIndex = 10u;
constexpr uint32_t kSpvBuiltInWorkgroupSize = 25u;
constexpr uint32_t kSpvDecorationBinding = 33u;
constexpr uint32_t kSpvDecorationDescriptorSet = 34u;
constexpr uint32_t kMaxSaneSpirvLocation = 4096u;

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

struct SpirvTypeDesc {
    enum class Kind : uint8_t {
        Unknown = 0u,
        Scalar,
        Vector,
        Matrix,
        Array,
        RuntimeArray,
        Image,
        Sampler,
        SampledImage,
        Struct,
        Pointer,
    };
    Kind kind = Kind::Unknown;
    uint32_t bit_width = 32u;
    bool is_float = false;
    bool is_signed = false;
    uint8_t image_dim = 0u;
    uint8_t image_arrayed = 0u;
    uint8_t image_ms = 0u;
    uint8_t image_sampled = 0u;
    uint32_t elem_type_id = 0u;
    uint32_t count = 0u; // vector width, matrix cols, or array length const id
    std::vector<uint32_t> member_types;
};

struct SpirvIoVar {
    uint32_t pointer_type_id = 0u;
    uint32_t storage_class = 0u;
};

struct SpirvMemberDecorKey {
    uint32_t struct_type_id = 0u;
    uint32_t member_index = 0u;
    [[nodiscard]] bool operator==(const SpirvMemberDecorKey&) const = default;
};

struct SpirvMemberDecorKeyHash {
    [[nodiscard]] size_t operator()(const SpirvMemberDecorKey& k) const noexcept {
        return std::hash<uint64_t>{}((uint64_t{k.struct_type_id} << 32u) | uint64_t{k.member_index});
    }
};

struct SpirvStaticUseCollector {
    struct RawEntryPoint {
        uint32_t exec_model = 0u;
        uint32_t func_id = 0u;
        std::string name;
        std::vector<uint32_t> interface_ids;
    };

    std::unordered_map<uint32_t, uint32_t> direct_set_decor;
    std::unordered_map<uint32_t, uint32_t> direct_binding_decor;
    std::unordered_map<uint32_t, uint32_t> direct_spec_id_decor;
    std::unordered_map<uint32_t, uint32_t> direct_location_decor;
    std::unordered_map<uint32_t, uint32_t> direct_component_decor;
    std::unordered_map<uint32_t, uint32_t> direct_index_decor;
    std::unordered_map<uint32_t, uint32_t> direct_builtin_decor;
    std::unordered_set<uint32_t> direct_patch_decor;
    std::unordered_set<uint32_t> direct_buffer_block_decor;
    std::unordered_map<SpirvMemberDecorKey, uint32_t, SpirvMemberDecorKeyHash> member_location_decor;
    std::unordered_map<SpirvMemberDecorKey, uint32_t, SpirvMemberDecorKeyHash> member_component_decor;
    std::unordered_map<SpirvMemberDecorKey, uint32_t, SpirvMemberDecorKeyHash> member_builtin_decor;
    std::unordered_map<uint32_t, SpirvTypeDesc> types;
    std::unordered_map<uint32_t, uint32_t> var_pointer_types;
    std::unordered_map<uint32_t, uint32_t> var_storage_classes;
    std::unordered_map<uint32_t, SpirvIoVar> io_vars;
    std::unordered_set<uint32_t> push_constant_vars;
    std::unordered_map<uint32_t, uint32_t> scalar_u32_consts;
    std::unordered_map<uint32_t, std::array<uint32_t, 3>> composite_3_consts;
    std::unordered_map<uint32_t, std::array<uint32_t, 3>> entry_local_sizes;
    std::unordered_map<uint32_t, std::array<uint32_t, 3>> entry_local_size_ids;
    uint32_t workgroup_size_const_id = 0u;
    std::unordered_map<uint32_t, std::vector<uint32_t>> group_members;
    std::vector<RawEntryPoint> raw_entries;
    std::vector<uint32_t> capabilities;
    std::vector<std::string> extensions;
    std::vector<std::string> ext_inst_imports;
    struct AccessChainOp {
        uint32_t result_id = 0u;
        uint32_t base_id = 0u;
        uint32_t first_idx_id = 0u;
        uint32_t second_idx_id = 0u;
        bool has_first = false;
        bool has_second = false;
    };
    struct FuncCallSite {
        uint32_t callee_id = 0u;
        std::vector<uint32_t> arg_ids;
    };
    struct SampledImageOp {
        uint32_t result_id = 0u;
        uint32_t image_id = 0u;
        uint32_t sampler_id = 0u;
    };
    std::unordered_map<uint32_t, std::vector<uint32_t>> func_calls;
    std::unordered_map<uint32_t, std::vector<FuncCallSite>> func_call_sites;
    std::unordered_map<uint32_t, std::vector<uint32_t>> func_params;
    std::unordered_map<uint32_t, std::vector<AccessChainOp>> func_access_chains;
    std::unordered_map<uint32_t, std::vector<std::pair<uint32_t, uint32_t>>> func_copy_objects;
    std::unordered_map<uint32_t, std::vector<std::pair<uint32_t, uint32_t>>> func_loads;
    std::unordered_map<uint32_t, std::vector<SampledImageOp>> func_sampled_images;
    std::unordered_map<uint32_t, std::vector<uint32_t>> func_unnorm_forbidden_samples;
    std::unordered_map<uint32_t, std::vector<uint32_t>> func_stored_ptrs;
    std::unordered_map<uint32_t, std::vector<uint32_t>> func_refs;
    uint32_t current_func = 0u;
    bool has_invalid_interface_decor = false;
};

[[nodiscard]] bool read_spv_literal_string(
    const spv_parsed_instruction_t* inst,
    uint16_t operand_index,
    std::string& out) {
    if (inst == nullptr || inst->words == nullptr || inst->operands == nullptr ||
        operand_index >= inst->num_operands) {
        return false;
    }
    const auto& op = inst->operands[operand_index];
    if (op.type != SPV_OPERAND_TYPE_LITERAL_STRING ||
        static_cast<uint32_t>(op.offset) + static_cast<uint32_t>(op.num_words) > inst->num_words) {
        return false;
    }
    const char* raw = reinterpret_cast<const char*>(inst->words + op.offset);
    const size_t max_bytes = static_cast<size_t>(op.num_words) * sizeof(uint32_t);
    size_t len = 0u;
    while (len < max_bytes && raw[len] != '\0') {
        ++len;
    }
    out.assign(raw, len);
    return true;
}

spv_result_t on_spirv_instruction(void* user_data, const spv_parsed_instruction_t* inst) {
    if (user_data == nullptr || inst == nullptr || inst->words == nullptr) {
        return SPV_ERROR_INTERNAL;
    }
    auto* c = static_cast<SpirvStaticUseCollector*>(user_data);
    try {
        switch (inst->opcode) {
            case kSpvOpExtension: {
                std::string ext_name;
                if (read_spv_literal_string(inst, 0u, ext_name)) {
                    c->extensions.push_back(std::move(ext_name));
                }
                break;
            }
            case kSpvOpExtInstImport: {
                std::string ext_inst_name;
                if (read_spv_literal_string(inst, 1u, ext_inst_name)) {
                    c->ext_inst_imports.push_back(std::move(ext_inst_name));
                }
                break;
            }
            case kSpvOpCapability:
                if (inst->num_words >= 2u) {
                    c->capabilities.push_back(inst->words[1]);
                }
                break;
            case kSpvOpTypeBool:
                if (inst->num_words >= 2u && inst->result_id != 0u) {
                    SpirvTypeDesc td{};
                    td.kind = SpirvTypeDesc::Kind::Scalar;
                    td.bit_width = 32u;
                    c->types[inst->result_id] = std::move(td);
                }
                break;
            case kSpvOpTypeInt:
            case kSpvOpTypeFloat:
                if (inst->num_words >= 3u && inst->result_id != 0u) {
                    SpirvTypeDesc td{};
                    td.kind = SpirvTypeDesc::Kind::Scalar;
                    td.bit_width = inst->words[2];
                    td.is_float = (inst->opcode == kSpvOpTypeFloat);
                    td.is_signed =
                        (inst->opcode == kSpvOpTypeInt && inst->num_words >= 4u && inst->words[3] != 0u);
                    c->types[inst->result_id] = std::move(td);
                }
                break;
            case kSpvOpTypeVector:
                if (inst->num_words >= 4u && inst->result_id != 0u) {
                    SpirvTypeDesc td{};
                    td.kind = SpirvTypeDesc::Kind::Vector;
                    td.elem_type_id = inst->words[2];
                    td.count = inst->words[3];
                    c->types[inst->result_id] = std::move(td);
                }
                break;
            case kSpvOpTypeMatrix:
                if (inst->num_words >= 4u && inst->result_id != 0u) {
                    SpirvTypeDesc td{};
                    td.kind = SpirvTypeDesc::Kind::Matrix;
                    td.elem_type_id = inst->words[2];
                    td.count = inst->words[3];
                    c->types[inst->result_id] = std::move(td);
                }
                break;
            case kSpvOpTypeImage:
                if (inst->num_words >= 8u && inst->result_id != 0u) {
                    SpirvTypeDesc td{};
                    td.kind = SpirvTypeDesc::Kind::Image;
                    td.elem_type_id = inst->words[2];
                    td.image_dim = static_cast<uint8_t>(inst->words[3] & 0xFFu);
                    td.image_arrayed = static_cast<uint8_t>(inst->words[5] != 0u ? 1u : 0u);
                    td.image_ms = static_cast<uint8_t>(inst->words[6] != 0u ? 1u : 0u);
                    td.image_sampled = static_cast<uint8_t>(inst->words[7] & 0xFFu);
                    c->types[inst->result_id] = std::move(td);
                }
                break;
            case kSpvOpTypeSampler:
                if (inst->num_words >= 2u && inst->result_id != 0u) {
                    SpirvTypeDesc td{};
                    td.kind = SpirvTypeDesc::Kind::Sampler;
                    c->types[inst->result_id] = std::move(td);
                }
                break;
            case kSpvOpTypeSampledImage:
                if (inst->num_words >= 3u && inst->result_id != 0u) {
                    SpirvTypeDesc td{};
                    td.kind = SpirvTypeDesc::Kind::SampledImage;
                    td.elem_type_id = inst->words[2];
                    c->types[inst->result_id] = std::move(td);
                }
                break;
            case kSpvOpTypeArray:
                if (inst->num_words >= 4u && inst->result_id != 0u) {
                    SpirvTypeDesc td{};
                    td.kind = SpirvTypeDesc::Kind::Array;
                    td.elem_type_id = inst->words[2];
                    td.count = inst->words[3];
                    c->types[inst->result_id] = std::move(td);
                }
                break;
            case kSpvOpTypeRuntimeArray:
                if (inst->num_words >= 3u && inst->result_id != 0u) {
                    SpirvTypeDesc td{};
                    td.kind = SpirvTypeDesc::Kind::RuntimeArray;
                    td.elem_type_id = inst->words[2];
                    c->types[inst->result_id] = std::move(td);
                }
                break;
            case kSpvOpTypeStruct:
                if (inst->num_words >= 2u && inst->result_id != 0u) {
                    SpirvTypeDesc td{};
                    td.kind = SpirvTypeDesc::Kind::Struct;
                    td.member_types.reserve(static_cast<size_t>(inst->num_words - 2u));
                    for (uint16_t i = 2u; i < inst->num_words; ++i) {
                        td.member_types.push_back(inst->words[i]);
                    }
                    c->types[inst->result_id] = std::move(td);
                }
                break;
            case kSpvOpTypePointer:
                if (inst->num_words >= 4u && inst->result_id != 0u) {
                    SpirvTypeDesc td{};
                    td.kind = SpirvTypeDesc::Kind::Pointer;
                    td.elem_type_id = inst->words[3];
                    c->types[inst->result_id] = std::move(td);
                }
                break;
            case kSpvOpDecorate:
                if (inst->num_words >= 3u) {
                    const uint32_t target = inst->words[1];
                    const uint32_t decor = inst->words[2];
                    if (decor == kSpvDecorationPatch) {
                        c->direct_patch_decor.insert(target);
                    } else if (decor == kSpvDecorationBufferBlock) {
                        c->direct_buffer_block_decor.insert(target);
                    } else if (inst->num_words >= 4u) {
                        const uint32_t val = inst->words[3];
                        if (decor == kSpvDecorationDescriptorSet) {
                            c->direct_set_decor[target] = val;
                        } else if (decor == kSpvDecorationBinding) {
                            c->direct_binding_decor[target] = val;
                        } else if (decor == kSpvDecorationSpecId) {
                            c->direct_spec_id_decor[target] = val;
                        } else if (decor == kSpvDecorationLocation) {
                            c->direct_location_decor[target] = val;
                            if (val >= kMaxSaneSpirvLocation) {
                                c->has_invalid_interface_decor = true;
                            }
                        } else if (decor == kSpvDecorationComponent) {
                            c->direct_component_decor[target] = val;
                            if (val >= 4u) {
                                c->has_invalid_interface_decor = true;
                            }
                        } else if (decor == kSpvDecorationIndex) {
                            c->direct_index_decor[target] = val;
                            if (val > 1u) {
                                c->has_invalid_interface_decor = true;
                            }
                        } else if (decor == kSpvDecorationBuiltIn) {
                            c->direct_builtin_decor[target] = val;
                            if (val == kSpvBuiltInWorkgroupSize) {
                                c->workgroup_size_const_id = target;
                            }
                        }
                    }
                }
                break;
            case kSpvOpMemberDecorate:
                if (inst->num_words >= 5u) {
                    const SpirvMemberDecorKey key{inst->words[1], inst->words[2]};
                    const uint32_t decor = inst->words[3];
                    const uint32_t val = inst->words[4];
                    if (decor == kSpvDecorationLocation) {
                        c->member_location_decor[key] = val;
                        if (val >= kMaxSaneSpirvLocation) {
                            c->has_invalid_interface_decor = true;
                        }
                    } else if (decor == kSpvDecorationComponent) {
                        c->member_component_decor[key] = val;
                        if (val >= 4u) {
                            c->has_invalid_interface_decor = true;
                        }
                    } else if (decor == kSpvDecorationBuiltIn) {
                        c->member_builtin_decor[key] = val;
                    }
                }
                break;
            case kSpvOpConstant:
            case kSpvOpSpecConstant:
                if (inst->num_words == 4u && inst->result_id != 0u) {
                    c->scalar_u32_consts[inst->result_id] = inst->words[3];
                }
                break;
            case kSpvOpConstantNull:
                if (inst->num_words >= 3u && inst->result_id != 0u) {
                    if (const auto tit = c->types.find(inst->words[1]);
                        tit != c->types.end() &&
                        tit->second.kind == SpirvTypeDesc::Kind::Scalar &&
                        !tit->second.is_float) {
                        c->scalar_u32_consts[inst->result_id] = 0u;
                    }
                }
                break;
            case kSpvOpConstantComposite:
            case kSpvOpSpecConstantComposite:
                if (inst->num_words == 6u && inst->result_id != 0u) {
                    c->composite_3_consts[inst->result_id] = {
                        inst->words[3], inst->words[4], inst->words[5]};
                }
                break;
            case kSpvOpVariable:
                if (inst->num_words >= 4u && inst->result_id != 0u) {
                    c->var_pointer_types[inst->result_id] = inst->words[1];
                    c->var_storage_classes[inst->result_id] = inst->words[3];
                    if (inst->words[3] == kSpvStorageClassPushConstant) {
                        c->push_constant_vars.insert(inst->result_id);
                    } else if (inst->words[3] == kSpvStorageClassInput ||
                               inst->words[3] == kSpvStorageClassOutput) {
                        c->io_vars[inst->result_id] = SpirvIoVar{
                            .pointer_type_id = inst->words[1],
                            .storage_class = inst->words[3],
                        };
                    }
                }
                break;
            case kSpvOpExecutionMode:
                if (inst->num_words >= 6u && inst->words[2] == kSpvExecutionModeLocalSize) {
                    c->entry_local_sizes[inst->words[1]] = {
                        inst->words[3], inst->words[4], inst->words[5]};
                }
                break;
            case kSpvOpExecutionModeId:
                if (inst->num_words >= 6u && inst->words[2] == kSpvExecutionModeLocalSizeId) {
                    c->entry_local_size_ids[inst->words[1]] = {
                        inst->words[3], inst->words[4], inst->words[5]};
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
                        std::vector<uint32_t> iface_ids;
                        for (uint16_t oi = 3u; oi < inst->num_operands; ++oi) {
                            const auto& op = inst->operands[oi];
                            if (op.type == SPV_OPERAND_TYPE_ID && op.num_words == 1u &&
                                op.offset < inst->num_words) {
                                iface_ids.push_back(inst->words[op.offset]);
                            }
                        }
                        c->raw_entries.push_back(SpirvStaticUseCollector::RawEntryPoint{
                            .exec_model = inst->words[1],
                            .func_id = inst->words[2],
                            .name = std::string(raw, len),
                            .interface_ids = std::move(iface_ids),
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
            if (inst->opcode == kSpvOpFunctionParameter && inst->result_id != 0u) {
                c->func_params[c->current_func].push_back(inst->result_id);
            } else if (inst->opcode == kSpvOpFunctionCall && inst->num_words >= 4u) {
                c->func_calls[c->current_func].push_back(inst->words[3]);
                SpirvStaticUseCollector::FuncCallSite cs{.callee_id = inst->words[3], .arg_ids = {}};
                for (uint16_t ai = 4u; ai < inst->num_words; ++ai) {
                    cs.arg_ids.push_back(inst->words[ai]);
                }
                c->func_call_sites[c->current_func].push_back(std::move(cs));
            } else if ((inst->opcode == kSpvOpAccessChain || inst->opcode == kSpvOpInBoundsAccessChain) &&
                       inst->num_words >= 4u && inst->result_id != 0u) {
                SpirvStaticUseCollector::AccessChainOp ac{};
                ac.result_id = inst->result_id;
                ac.base_id = inst->words[3];
                if (inst->num_words >= 5u) {
                    ac.has_first = true;
                    ac.first_idx_id = inst->words[4];
                }
                if (inst->num_words >= 6u) {
                    ac.has_second = true;
                    ac.second_idx_id = inst->words[5];
                }
                c->func_access_chains[c->current_func].push_back(ac);
            } else if ((inst->opcode == kSpvOpPtrAccessChain || inst->opcode == kSpvOpInBoundsPtrAccessChain) &&
                       inst->num_words >= 5u && inst->result_id != 0u) {
                SpirvStaticUseCollector::AccessChainOp ac{};
                ac.result_id = inst->result_id;
                ac.base_id = inst->words[3];
                if (inst->num_words >= 6u) {
                    ac.has_first = true;
                    ac.first_idx_id = inst->words[5];
                }
                if (inst->num_words >= 7u) {
                    ac.has_second = true;
                    ac.second_idx_id = inst->words[6];
                }
                c->func_access_chains[c->current_func].push_back(ac);
            } else if (inst->opcode == kSpvOpCopyObject && inst->num_words >= 4u && inst->result_id != 0u) {
                c->func_copy_objects[c->current_func].emplace_back(inst->result_id, inst->words[3]);
            } else if (inst->opcode == kSpvOpLoad && inst->num_words >= 4u && inst->result_id != 0u) {
                c->func_loads[c->current_func].emplace_back(inst->result_id, inst->words[3]);
            } else if (inst->opcode == kSpvOpSampledImage && inst->num_words >= 5u && inst->result_id != 0u) {
                c->func_sampled_images[c->current_func].push_back(SpirvStaticUseCollector::SampledImageOp{
                    .result_id = inst->result_id,
                    .image_id = inst->words[3],
                    .sampler_id = inst->words[4],
                });
            } else if (is_unnorm_forbidden_sample_op(inst->opcode) && inst->num_words >= 4u) {
                c->func_unnorm_forbidden_samples[c->current_func].push_back(inst->words[3]);
            } else if ((inst->opcode == kSpvOpStore || inst->opcode == kSpvOpCopyMemory ||
                        inst->opcode == kSpvOpCopyMemorySized) &&
                       inst->num_words >= 3u) {
                c->func_stored_ptrs[c->current_func].push_back(inst->words[1]);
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

struct TypeLocationFootprint {
    uint32_t locations = 1u;
    uint32_t last_loc_components = 4u;
    uint8_t first_loc_mask_unshifted = 0xFu;
    uint8_t last_loc_mask_unshifted = 0xFu;
    bool is_64bit_vec3 = false;
    uint8_t numeric_class = 0u;
    bool is_signed = false;
    bool valid = true;
};

[[nodiscard]] TypeLocationFootprint compute_type_location_footprint(
    const SpirvStaticUseCollector& col,
    uint32_t type_id,
    uint32_t depth = 0u) noexcept {
    if (depth > 32u) {
        return {.locations = 1u, .last_loc_components = 4u, .valid = false};
    }
    const auto it = col.types.find(type_id);
    if (it == col.types.end()) {
        return {.locations = 1u, .last_loc_components = 4u, .valid = false};
    }
    const SpirvTypeDesc& td = it->second;
    switch (td.kind) {
        case SpirvTypeDesc::Kind::Scalar: {
            const uint32_t comps = (td.bit_width >= 64u) ? 2u : 1u;
            const uint8_t mask = static_cast<uint8_t>((1u << comps) - 1u);
            uint8_t nc = 0u;
            if (td.is_float) {
                nc = (td.bit_width == 16u) ? 1u : (td.bit_width == 64u ? 3u : 2u);
            } else {
                nc = (td.bit_width == 8u) ? 4u : (td.bit_width == 16u ? 5u : (td.bit_width == 64u ? 7u : 6u));
            }
            return {
                .locations = 1u,
                .last_loc_components = comps,
                .first_loc_mask_unshifted = mask,
                .last_loc_mask_unshifted = mask,
                .is_64bit_vec3 = false,
                .numeric_class = nc,
                .is_signed = td.is_signed,
                .valid = true,
            };
        }
        case SpirvTypeDesc::Kind::Vector: {
            const auto elem = compute_type_location_footprint(col, td.elem_type_id, depth + 1u);
            if (!elem.valid || td.count == 0u || td.count > 4u) {
                return {.locations = 1u, .last_loc_components = 4u, .valid = false};
            }
            const uint32_t total_comps = elem.last_loc_components * td.count;
            if (total_comps <= 4u) {
                const uint8_t mask = static_cast<uint8_t>((1u << total_comps) - 1u);
                return {
                    .locations = 1u,
                    .last_loc_components = total_comps,
                    .first_loc_mask_unshifted = mask,
                    .last_loc_mask_unshifted = mask,
                    .is_64bit_vec3 = false,
                    .numeric_class = elem.numeric_class,
                    .is_signed = elem.is_signed,
                    .valid = true,
                };
            }
            // 64-bit vec3 (6 comps -> 2 locs, 2 comps in 2nd) or vec4 (8 comps -> 2 locs, 4 comps in 2nd).
            const uint32_t last_c = ((total_comps - 1u) % 4u) + 1u;
            return {
                .locations = (total_comps + 3u) / 4u,
                .last_loc_components = last_c,
                .first_loc_mask_unshifted = 0xFu,
                .last_loc_mask_unshifted = static_cast<uint8_t>((1u << last_c) - 1u),
                .is_64bit_vec3 = (total_comps == 6u),
                .numeric_class = elem.numeric_class,
                .is_signed = elem.is_signed,
                .valid = true,
            };
        }
        case SpirvTypeDesc::Kind::Matrix: {
            const auto col_fp = compute_type_location_footprint(col, td.elem_type_id, depth + 1u);
            if (!col_fp.valid || td.count == 0u || td.count > 4u) {
                return {.locations = 1u, .last_loc_components = 4u, .valid = false};
            }
            const uint64_t total_locs = uint64_t{col_fp.locations} * uint64_t{td.count};
            if (total_locs == 0ULL || total_locs > kMaxSaneSpirvLocation) {
                return {.locations = 1u, .last_loc_components = 4u, .valid = false};
            }
            return {
                .locations = static_cast<uint32_t>(total_locs),
                .last_loc_components = col_fp.last_loc_components,
                .first_loc_mask_unshifted = col_fp.first_loc_mask_unshifted,
                .last_loc_mask_unshifted = col_fp.last_loc_mask_unshifted,
                .is_64bit_vec3 = col_fp.is_64bit_vec3,
                .numeric_class = col_fp.numeric_class,
                .is_signed = col_fp.is_signed,
                .valid = true,
            };
        }
        case SpirvTypeDesc::Kind::Array: {
            const auto elem_fp = compute_type_location_footprint(col, td.elem_type_id, depth + 1u);
            const auto cit = col.scalar_u32_consts.find(td.count);
            if (!elem_fp.valid || cit == col.scalar_u32_consts.end() || cit->second == 0u) {
                return {.locations = 1u, .last_loc_components = 4u, .valid = false};
            }
            const uint64_t total_locs = uint64_t{elem_fp.locations} * uint64_t{cit->second};
            if (total_locs == 0ULL || total_locs > kMaxSaneSpirvLocation) {
                return {.locations = 1u, .last_loc_components = 4u, .valid = false};
            }
            return {
                .locations = static_cast<uint32_t>(total_locs),
                .last_loc_components = elem_fp.last_loc_components,
                .first_loc_mask_unshifted = elem_fp.first_loc_mask_unshifted,
                .last_loc_mask_unshifted = elem_fp.last_loc_mask_unshifted,
                .is_64bit_vec3 = elem_fp.is_64bit_vec3,
                .numeric_class = elem_fp.numeric_class,
                .is_signed = elem_fp.is_signed,
                .valid = true,
            };
        }
        case SpirvTypeDesc::Kind::Struct: {
            uint64_t total_locs = 0ULL;
            uint32_t last_comps = 4u;
            for (uint32_t mem_tid : td.member_types) {
                const auto mfp = compute_type_location_footprint(col, mem_tid, depth + 1u);
                if (!mfp.valid) {
                    return {.locations = 1u, .last_loc_components = 4u, .valid = false};
                }
                total_locs += uint64_t{mfp.locations};
                if (total_locs > kMaxSaneSpirvLocation) {
                    return {.locations = 1u, .last_loc_components = 4u, .valid = false};
                }
                last_comps = mfp.last_loc_components;
            }
            return {
                .locations = (total_locs == 0ULL) ? 1u : static_cast<uint32_t>(total_locs),
                .last_loc_components = last_comps,
                .first_loc_mask_unshifted = 0xFu,
                .last_loc_mask_unshifted = static_cast<uint8_t>((1u << last_comps) - 1u),
                .is_64bit_vec3 = false,
                .numeric_class = 0u,
                .is_signed = false,
                .valid = true,
            };
        }
        default:
            return {.locations = 1u, .last_loc_components = 4u, .valid = false};
    }
}

[[nodiscard]] uint32_t builtin_counted_components(
    const SpirvStaticUseCollector& col,
    uint32_t builtin_id,
    uint32_t value_type_id,
    uint32_t& clip_count,
    uint32_t& cull_count) noexcept {
    switch (builtin_id) {
        case kSpvBuiltInPosition:
            return 4u;
        case kSpvBuiltInPointSize:
        case kSpvBuiltInPrimitiveId:
        case kSpvBuiltInLayer:
        case kSpvBuiltInViewportIndex:
            return 1u;
        case kSpvBuiltInClipDistance:
        case kSpvBuiltInCullDistance: {
            uint32_t len = 1u;
            if (const auto tit = col.types.find(value_type_id);
                tit != col.types.end() && tit->second.kind == SpirvTypeDesc::Kind::Array) {
                if (const auto cit = col.scalar_u32_consts.find(tit->second.count);
                    cit != col.scalar_u32_consts.end()) {
                    len = cit->second;
                }
            }
            if (builtin_id == kSpvBuiltInClipDistance) {
                clip_count = std::max(clip_count, len);
            } else {
                cull_count = std::max(cull_count, len);
            }
            return len;
        }
        default:
            return 0u;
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

    // Resolve OpDecorate + OpGroupDecorate into variable_id -> decoration value.
    auto resolve_group_decor = [&](const std::unordered_map<uint32_t, uint32_t>& direct) {
        std::unordered_map<uint32_t, uint32_t> resolved = direct;
        if (col.group_members.empty()) {
            return resolved;
        }
        std::queue<uint32_t> q;
        std::unordered_set<uint32_t> seen_groups;
        for (const auto& [gid, val] : direct) {
            (void)val;
            if (col.group_members.contains(gid) && seen_groups.insert(gid).second) {
                q.push(gid);
            }
        }
        while (!q.empty()) {
            const uint32_t gid = q.front();
            q.pop();
            const uint32_t val = resolved[gid];
            const auto mit = col.group_members.find(gid);
            if (mit == col.group_members.end()) {
                continue;
            }
            for (uint32_t member : mit->second) {
                resolved.try_emplace(member, val);
                if (col.group_members.contains(member) && seen_groups.insert(member).second) {
                    q.push(member);
                }
            }
        }
        return resolved;
    };
    auto resolve_group_flag = [&](const std::unordered_set<uint32_t>& direct) {
        std::unordered_set<uint32_t> resolved = direct;
        if (col.group_members.empty()) {
            return resolved;
        }
        std::queue<uint32_t> q;
        std::unordered_set<uint32_t> seen_groups;
        for (uint32_t gid : direct) {
            if (col.group_members.contains(gid) && seen_groups.insert(gid).second) {
                q.push(gid);
            }
        }
        while (!q.empty()) {
            const uint32_t gid = q.front();
            q.pop();
            const auto mit = col.group_members.find(gid);
            if (mit == col.group_members.end()) {
                continue;
            }
            for (uint32_t member : mit->second) {
                resolved.insert(member);
                if (col.group_members.contains(member) && seen_groups.insert(member).second) {
                    q.push(member);
                }
            }
        }
        return resolved;
    };
    const std::unordered_map<uint32_t, uint32_t> var_to_set = resolve_group_decor(col.direct_set_decor);
    const std::unordered_map<uint32_t, uint32_t> var_to_binding = resolve_group_decor(col.direct_binding_decor);
    const std::unordered_map<uint32_t, uint32_t> var_to_location = resolve_group_decor(col.direct_location_decor);
    const std::unordered_map<uint32_t, uint32_t> var_to_component = resolve_group_decor(col.direct_component_decor);
    const std::unordered_map<uint32_t, uint32_t> var_to_index = resolve_group_decor(col.direct_index_decor);
    const std::unordered_map<uint32_t, uint32_t> var_to_builtin = resolve_group_decor(col.direct_builtin_decor);
    const std::unordered_set<uint32_t> var_is_patch = resolve_group_flag(col.direct_patch_decor);
    const std::unordered_set<uint32_t> type_is_buffer_block = resolve_group_flag(col.direct_buffer_block_decor);

    out_use.entry_points.clear();
    out_use.entry_points.reserve(col.raw_entries.size());
    out_use.capabilities = std::move(col.capabilities);
    std::sort(out_use.capabilities.begin(), out_use.capabilities.end());
    out_use.capabilities.erase(
        std::unique(out_use.capabilities.begin(), out_use.capabilities.end()),
        out_use.capabilities.end());
    out_use.extensions = std::move(col.extensions);
    std::sort(out_use.extensions.begin(), out_use.extensions.end());
    out_use.extensions.erase(
        std::unique(out_use.extensions.begin(), out_use.extensions.end()),
        out_use.extensions.end());
    out_use.ext_inst_imports = std::move(col.ext_inst_imports);
    std::sort(out_use.ext_inst_imports.begin(), out_use.ext_inst_imports.end());
    out_use.ext_inst_imports.erase(
        std::unique(out_use.ext_inst_imports.begin(), out_use.ext_inst_imports.end()),
        out_use.ext_inst_imports.end());
    out_use.has_unsupported_execution_model = false;
    out_use.has_invalid_interface_decor = col.has_invalid_interface_decor;
    auto resolve_var_resource_kind = [&](uint32_t var_id) noexcept -> SpirvResourceKind {
        const auto vit = col.var_pointer_types.find(var_id);
        if (vit == col.var_pointer_types.end()) {
            return SpirvResourceKind::Unknown;
        }
        const auto ptit = col.types.find(vit->second);
        if (ptit == col.types.end() || ptit->second.kind != SpirvTypeDesc::Kind::Pointer) {
            return SpirvResourceKind::Unknown;
        }
        const auto scit = col.var_storage_classes.find(var_id);
        const uint32_t sc = (scit != col.var_storage_classes.end()) ? scit->second : 0u;
        uint32_t tid = ptit->second.elem_type_id;
        for (uint32_t depth = 0u; depth < 8u; ++depth) {
            const auto tit = col.types.find(tid);
            if (tit == col.types.end()) {
                return SpirvResourceKind::Unknown;
            }
            const auto& td = tit->second;
            if (td.kind == SpirvTypeDesc::Kind::Array ||
                td.kind == SpirvTypeDesc::Kind::RuntimeArray) {
                tid = td.elem_type_id;
                continue;
            }
            if (td.kind == SpirvTypeDesc::Kind::Sampler) {
                return SpirvResourceKind::Sampler;
            }
            if (td.kind == SpirvTypeDesc::Kind::SampledImage) {
                return SpirvResourceKind::CombinedImageSampler;
            }
            if (td.kind == SpirvTypeDesc::Kind::Image) {
                if (td.image_dim == 6u) { // SpvDimSubpassData
                    return SpirvResourceKind::InputAttachment;
                }
                if (td.image_dim == 5u) { // SpvDimBuffer
                    if (td.image_sampled == 1u) return SpirvResourceKind::UniformTexelBuffer;
                    if (td.image_sampled == 2u) return SpirvResourceKind::StorageTexelBuffer;
                    return SpirvResourceKind::Unknown;
                }
                if (td.image_sampled == 1u) return SpirvResourceKind::SampledImage;
                if (td.image_sampled == 2u) return SpirvResourceKind::StorageImage;
                return SpirvResourceKind::Unknown;
            }
            if (td.kind == SpirvTypeDesc::Kind::Struct) {
                if (sc == kSpvStorageClassStorageBuffer) {
                    return SpirvResourceKind::StorageBuffer;
                }
                if (sc == kSpvStorageClassUniform) {
                    return type_is_buffer_block.contains(tid)
                               ? SpirvResourceKind::StorageBuffer
                               : SpirvResourceKind::UniformBuffer;
                }
            }
            return SpirvResourceKind::Unknown;
        }
        return SpirvResourceKind::Unknown;
    };
    auto resolve_var_image_type = [&](uint32_t var_id,
                                      uint8_t& out_dim,
                                      uint8_t& out_arrayed,
                                      uint8_t& out_ms) noexcept -> bool {
        const auto vit = col.var_pointer_types.find(var_id);
        if (vit == col.var_pointer_types.end()) {
            return false;
        }
        const auto ptit = col.types.find(vit->second);
        if (ptit == col.types.end() || ptit->second.kind != SpirvTypeDesc::Kind::Pointer) {
            return false;
        }
        uint32_t tid = ptit->second.elem_type_id;
        for (uint32_t depth = 0u; depth < 8u; ++depth) {
            const auto tit = col.types.find(tid);
            if (tit == col.types.end()) {
                return false;
            }
            const auto& td = tit->second;
            if (td.kind == SpirvTypeDesc::Kind::Array ||
                td.kind == SpirvTypeDesc::Kind::RuntimeArray ||
                td.kind == SpirvTypeDesc::Kind::SampledImage) {
                tid = td.elem_type_id;
                continue;
            }
            if (td.kind == SpirvTypeDesc::Kind::Image) {
                out_dim = td.image_dim;
                out_arrayed = td.image_arrayed;
                out_ms = td.image_ms;
                return true;
            }
            return false;
        }
        return false;
    };

    std::unordered_set<uint32_t> direct_point_size_vars;
    std::unordered_map<uint32_t, std::pair<uint32_t, bool>> struct_point_size_vars;
    for (const auto& [var_id, io] : col.io_vars) {
        if (io.storage_class != kSpvStorageClassOutput) {
            continue;
        }
        if (const auto bit = var_to_builtin.find(var_id);
            bit != var_to_builtin.end() && bit->second == kSpvBuiltInPointSize) {
            direct_point_size_vars.insert(var_id);
            continue;
        }
        const auto ptit = col.types.find(io.pointer_type_id);
        if (ptit == col.types.end() || ptit->second.kind != SpirvTypeDesc::Kind::Pointer) {
            continue;
        }
        uint32_t val_tid = ptit->second.elem_type_id;
        bool is_array = false;
        if (const auto vtit = col.types.find(val_tid);
            vtit != col.types.end() && vtit->second.kind == SpirvTypeDesc::Kind::Array) {
            val_tid = vtit->second.elem_type_id;
            is_array = true;
        }
        const auto stit = col.types.find(val_tid);
        if (stit != col.types.end() && stit->second.kind == SpirvTypeDesc::Kind::Struct) {
            for (uint32_t mi = 0u; mi < static_cast<uint32_t>(stit->second.member_types.size()); ++mi) {
                const SpirvMemberDecorKey mk{val_tid, mi};
                if (const auto mbit = col.member_builtin_decor.find(mk);
                    mbit != col.member_builtin_decor.end() && mbit->second == kSpvBuiltInPointSize) {
                    struct_point_size_vars[var_id] = {mi, is_array};
                    break;
                }
            }
        }
    }

    for (const auto& ep : col.raw_entries) {
        const uint32_t stage_bit = vk_stage_bit_for_execution_model(ep.exec_model);
        if (stage_bit == 0u) {
            out_use.has_unsupported_execution_model = true;
        }
        std::unordered_set<uint32_t> visited_funcs;
        std::queue<uint32_t> work;
        if (visited_funcs.insert(ep.func_id).second) {
            work.push(ep.func_id);
        }
        std::vector<uint32_t> used_sets;
        std::vector<uint32_t> used_var_refs;
        std::vector<SpirvDescriptorBindingUse> used_bindings;
        bool uses_pc = false;
        while (!work.empty()) {
            const uint32_t fid = work.front();
            work.pop();
            if (const auto rit = col.func_refs.find(fid); rit != col.func_refs.end()) {
                for (uint32_t ref_id : rit->second) {
                    if (const auto sit = var_to_set.find(ref_id); sit != var_to_set.end()) {
                        used_sets.push_back(sit->second);
                        if (var_to_binding.contains(ref_id)) {
                            used_var_refs.push_back(ref_id);
                        }
                    }
                    if (col.push_constant_vars.contains(ref_id)) {
                        uses_pc = true;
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
        std::unordered_set<uint32_t> unnorm_forbidden_ids;
        for (uint32_t fid : visited_funcs) {
            if (const auto uit = col.func_unnorm_forbidden_samples.find(fid);
                uit != col.func_unnorm_forbidden_samples.end()) {
                unnorm_forbidden_ids.insert(uit->second.begin(), uit->second.end());
            }
        }
        if (!unnorm_forbidden_ids.empty()) {
            for (uint32_t pass = 0u; pass < 16u; ++pass) {
                bool changed = false;
                for (uint32_t fid : visited_funcs) {
                    if (const auto sit = col.func_sampled_images.find(fid); sit != col.func_sampled_images.end()) {
                        for (const auto& si : sit->second) {
                            if (unnorm_forbidden_ids.contains(si.result_id)) {
                                if (unnorm_forbidden_ids.insert(si.image_id).second) changed = true;
                                if (unnorm_forbidden_ids.insert(si.sampler_id).second) changed = true;
                            }
                        }
                    }
                    if (const auto lit = col.func_loads.find(fid); lit != col.func_loads.end()) {
                        for (const auto& [res_id, ptr_id] : lit->second) {
                            if (unnorm_forbidden_ids.contains(res_id) &&
                                unnorm_forbidden_ids.insert(ptr_id).second) {
                                changed = true;
                            }
                        }
                    }
                    if (const auto ac_it = col.func_access_chains.find(fid); ac_it != col.func_access_chains.end()) {
                        for (const auto& ac : ac_it->second) {
                            if (unnorm_forbidden_ids.contains(ac.result_id) &&
                                unnorm_forbidden_ids.insert(ac.base_id).second) {
                                changed = true;
                            }
                        }
                    }
                    if (const auto co_it = col.func_copy_objects.find(fid); co_it != col.func_copy_objects.end()) {
                        for (const auto& [res_id, src_id] : co_it->second) {
                            if (unnorm_forbidden_ids.contains(res_id) &&
                                unnorm_forbidden_ids.insert(src_id).second) {
                                changed = true;
                            }
                        }
                    }
                    if (const auto cs_it = col.func_call_sites.find(fid); cs_it != col.func_call_sites.end()) {
                        for (const auto& cs : cs_it->second) {
                            const auto fp_it = col.func_params.find(cs.callee_id);
                            if (fp_it == col.func_params.end()) continue;
                            const size_t n = std::min(cs.arg_ids.size(), fp_it->second.size());
                            for (size_t k = 0u; k < n; ++k) {
                                if (unnorm_forbidden_ids.contains(fp_it->second[k]) &&
                                    unnorm_forbidden_ids.insert(cs.arg_ids[k]).second) {
                                    changed = true;
                                }
                            }
                        }
                    }
                }
                if (!changed) break;
            }
        }
        for (uint32_t ref_id : used_var_refs) {
            SpirvDescriptorBindingUse use{};
            use.set = var_to_set.at(ref_id);
            use.binding = var_to_binding.at(ref_id);
            use.has_image_type = resolve_var_image_type(
                ref_id, use.image_dim, use.image_arrayed, use.image_ms);
            use.forbids_unnormalized_sampler = unnorm_forbidden_ids.contains(ref_id);
            use.resource_kind = resolve_var_resource_kind(ref_id);
            used_bindings.push_back(use);
        }
        bool ep_writes_point_size = false;
        if (!direct_point_size_vars.empty() || !struct_point_size_vars.empty()) {
            std::unordered_set<uint32_t> ps_ptrs = direct_point_size_vars;
            std::unordered_map<uint32_t, std::pair<uint32_t, bool>> block_ptrs = struct_point_size_vars;
            for (uint32_t pass = 0u; pass < 16u; ++pass) {
                bool changed = false;
                for (uint32_t fid : visited_funcs) {
                    if (const auto co_it = col.func_copy_objects.find(fid); co_it != col.func_copy_objects.end()) {
                        for (const auto& [res_id, src_id] : co_it->second) {
                            if (ps_ptrs.contains(src_id) && ps_ptrs.insert(res_id).second) {
                                changed = true;
                            }
                            if (const auto b_it = block_ptrs.find(src_id); b_it != block_ptrs.end()) {
                                if (block_ptrs.emplace(res_id, b_it->second).second) {
                                    changed = true;
                                }
                            }
                        }
                    }
                    if (const auto ac_it = col.func_access_chains.find(fid); ac_it != col.func_access_chains.end()) {
                        for (const auto& ac : ac_it->second) {
                            if (ps_ptrs.contains(ac.base_id)) {
                                if (ps_ptrs.insert(ac.result_id).second) {
                                    changed = true;
                                }
                            } else if (const auto b_it = block_ptrs.find(ac.base_id); b_it != block_ptrs.end()) {
                                const uint32_t target_member = b_it->second.first;
                                const bool is_array = b_it->second.second;
                                if (!is_array && ac.has_first) {
                                    if (const auto cit = col.scalar_u32_consts.find(ac.first_idx_id);
                                        cit != col.scalar_u32_consts.end() && cit->second == target_member) {
                                        if (ps_ptrs.insert(ac.result_id).second) {
                                            changed = true;
                                        }
                                    }
                                } else if (is_array) {
                                    if (ac.has_second) {
                                        if (const auto cit = col.scalar_u32_consts.find(ac.second_idx_id);
                                            cit != col.scalar_u32_consts.end() && cit->second == target_member) {
                                            if (ps_ptrs.insert(ac.result_id).second) {
                                                changed = true;
                                            }
                                        }
                                    } else if (ac.has_first) {
                                        if (block_ptrs.emplace(ac.result_id, std::pair{target_member, false}).second) {
                                            changed = true;
                                        }
                                    }
                                }
                            }
                        }
                    }
                    if (const auto cs_it = col.func_call_sites.find(fid); cs_it != col.func_call_sites.end()) {
                        for (const auto& cs : cs_it->second) {
                            const auto fp_it = col.func_params.find(cs.callee_id);
                            if (fp_it == col.func_params.end()) {
                                continue;
                            }
                            const size_t n = std::min(cs.arg_ids.size(), fp_it->second.size());
                            for (size_t k = 0u; k < n; ++k) {
                                const uint32_t arg_id = cs.arg_ids[k];
                                const uint32_t param_id = fp_it->second[k];
                                if (ps_ptrs.contains(arg_id) && ps_ptrs.insert(param_id).second) {
                                    changed = true;
                                }
                                if (const auto b_it = block_ptrs.find(arg_id); b_it != block_ptrs.end()) {
                                    if (block_ptrs.emplace(param_id, b_it->second).second) {
                                        changed = true;
                                    }
                                }
                            }
                        }
                    }
                }
                if (!changed) {
                    break;
                }
            }
            for (uint32_t fid : visited_funcs) {
                const auto st_it = col.func_stored_ptrs.find(fid);
                if (st_it == col.func_stored_ptrs.end()) {
                    continue;
                }
                for (uint32_t ptr_id : st_it->second) {
                    if (ps_ptrs.contains(ptr_id) || block_ptrs.contains(ptr_id)) {
                        ep_writes_point_size = true;
                        break;
                    }
                }
                if (ep_writes_point_size) {
                    break;
                }
            }
        }
        std::sort(used_sets.begin(), used_sets.end());
        used_sets.erase(std::unique(used_sets.begin(), used_sets.end()), used_sets.end());
        std::sort(used_bindings.begin(), used_bindings.end());
        used_bindings.erase(std::unique(used_bindings.begin(), used_bindings.end()), used_bindings.end());

        // Extract interface variables (Input / Output) for VUID-RuntimeSpirv-Location-06272 & siblings.
        std::vector<SpirvInterfaceVar> ep_iface_vars;
        uint32_t ep_in_builtin_comps = 0u;
        uint32_t ep_out_builtin_comps = 0u;
        uint32_t ep_clip_count = 0u;
        uint32_t ep_cull_count = 0u;
        bool ep_invalid_iface = false;
        for (uint32_t var_id : ep.interface_ids) {
            const auto vit = col.io_vars.find(var_id);
            if (vit == col.io_vars.end()) {
                continue;
            }
            const bool is_output = (vit->second.storage_class == kSpvStorageClassOutput);
            const bool is_patch = var_is_patch.contains(var_id);
            const auto ptit = col.types.find(vit->second.pointer_type_id);
            if (ptit == col.types.end() || ptit->second.kind != SpirvTypeDesc::Kind::Pointer) {
                continue;
            }
            uint32_t val_type_id = ptit->second.elem_type_id;
            // Strip outermost per-vertex array dimension for non-Patch TCS output, TES input, GS input.
            const bool strip_outer_array = !is_patch && (
                (stage_bit == 0x00000002u && is_output) || // TESSELLATION_CONTROL output
                (stage_bit == 0x00000004u && !is_output) || // TESSELLATION_EVALUATION input
                (stage_bit == 0x00000008u && !is_output));  // GEOMETRY input
            if (strip_outer_array) {
                if (const auto vtit = col.types.find(val_type_id);
                    vtit != col.types.end() && vtit->second.kind == SpirvTypeDesc::Kind::Array) {
                    val_type_id = vtit->second.elem_type_id;
                }
            }
            if (const auto bit = var_to_builtin.find(var_id); bit != var_to_builtin.end()) {
                const uint32_t bc = builtin_counted_components(
                    col, bit->second, val_type_id, ep_clip_count, ep_cull_count);
                if (is_output) {
                    ep_out_builtin_comps += bc;
                } else {
                    ep_in_builtin_comps += bc;
                }
                continue;
            }
            const auto loc_it = var_to_location.find(var_id);
            const auto comp_it = var_to_component.find(var_id);
            const auto idx_it = var_to_index.find(var_id);
            const bool var_has_loc = (loc_it != var_to_location.end());
            const uint32_t var_loc = var_has_loc ? loc_it->second : 0u;
            const uint32_t var_comp = (comp_it != var_to_component.end()) ? comp_it->second : 0u;
            const bool var_has_idx = (idx_it != var_to_index.end());
            const uint32_t var_idx = var_has_idx ? idx_it->second : 0u;

            const auto vtit = col.types.find(val_type_id);
            if (vtit != col.types.end() && vtit->second.kind == SpirvTypeDesc::Kind::Struct) {
                uint64_t next_loc = var_loc;
                bool has_running_loc = var_has_loc;
                for (uint32_t mi = 0u; mi < static_cast<uint32_t>(vtit->second.member_types.size()); ++mi) {
                    const uint32_t mtid = vtit->second.member_types[mi];
                    const SpirvMemberDecorKey mk{val_type_id, mi};
                    if (const auto mbit = col.member_builtin_decor.find(mk);
                        mbit != col.member_builtin_decor.end()) {
                        const uint32_t bc = builtin_counted_components(
                            col, mbit->second, mtid, ep_clip_count, ep_cull_count);
                        if (is_output) {
                            ep_out_builtin_comps += bc;
                        } else {
                            ep_in_builtin_comps += bc;
                        }
                        continue;
                    }
                    if (stage_bit == 0x00000020u) { // VK_SHADER_STAGE_COMPUTE_BIT: only BuiltIn I/O allowed
                        ep_invalid_iface = true;
                        continue;
                    }
                    const auto mloc_it = col.member_location_decor.find(mk);
                    uint64_t mem_loc = 0ULL;
                    if (mloc_it != col.member_location_decor.end()) {
                        mem_loc = mloc_it->second;
                        has_running_loc = true;
                    } else if (has_running_loc) {
                        mem_loc = next_loc;
                    } else {
                        ep_invalid_iface = true;
                        continue;
                    }
                    const auto mcomp_it = col.member_component_decor.find(mk);
                    const uint32_t mem_comp =
                        (mcomp_it != col.member_component_decor.end()) ? mcomp_it->second : 0u;
                    const auto fp = compute_type_location_footprint(col, mtid);
                    if (!fp.valid || mem_loc >= kMaxSaneSpirvLocation || mem_comp >= 4u ||
                        mem_comp + fp.last_loc_components > 4u ||
                        mem_loc + fp.locations > kMaxSaneSpirvLocation) {
                        ep_invalid_iface = true;
                        continue;
                    }
                    ep_iface_vars.push_back(SpirvInterfaceVar{
                        .is_output = is_output,
                        .is_patch = is_patch,
                        .location = static_cast<uint32_t>(mem_loc),
                        .component = mem_comp,
                        .consumed_locations = fp.locations,
                        .last_loc_components = fp.last_loc_components,
                        .first_loc_comp_mask = static_cast<uint8_t>((fp.first_loc_mask_unshifted << mem_comp) & 0xFu),
                        .last_loc_comp_mask = static_cast<uint8_t>((fp.last_loc_mask_unshifted << mem_comp) & 0xFu),
                        .is_64bit_vec3 = fp.is_64bit_vec3,
                        .numeric_class = fp.numeric_class,
                        .is_signed = fp.is_signed,
                        .has_index = var_has_idx,
                        .blend_index = var_idx,
                    });
                    next_loc = mem_loc + fp.locations;
                }
            } else if (stage_bit == 0x00000020u || !var_has_loc) {
                // Non-BuiltIn Input/Output variables are illegal in GLCompute and require a Location elsewhere.
                ep_invalid_iface = true;
            } else {
                const auto fp = compute_type_location_footprint(col, val_type_id);
                if (!fp.valid || var_loc >= kMaxSaneSpirvLocation || var_comp >= 4u ||
                    var_comp + fp.last_loc_components > 4u ||
                    uint64_t{var_loc} + uint64_t{fp.locations} > kMaxSaneSpirvLocation) {
                    ep_invalid_iface = true;
                } else {
                    ep_iface_vars.push_back(SpirvInterfaceVar{
                        .is_output = is_output,
                        .is_patch = is_patch,
                        .location = var_loc,
                        .component = var_comp,
                        .consumed_locations = fp.locations,
                        .last_loc_components = fp.last_loc_components,
                        .first_loc_comp_mask = static_cast<uint8_t>((fp.first_loc_mask_unshifted << var_comp) & 0xFu),
                        .last_loc_comp_mask = static_cast<uint8_t>((fp.last_loc_mask_unshifted << var_comp) & 0xFu),
                        .is_64bit_vec3 = fp.is_64bit_vec3,
                        .numeric_class = fp.numeric_class,
                        .is_signed = fp.is_signed,
                        .has_index = var_has_idx,
                        .blend_index = var_idx,
                    });
                }
            }
        }

        bool has_local_sz = false;
        std::array<uint32_t, 3> local_sz{0u, 0u, 0u};
        std::array<bool, 3> local_sz_is_spec{false, false, false};
        std::array<uint32_t, 3> local_sz_spec_id{0u, 0u, 0u};
        auto apply_id_triple = [&](const std::array<uint32_t, 3>& ids) {
            bool all_found = true;
            std::array<uint32_t, 3> vals{0u, 0u, 0u};
            std::array<bool, 3> is_sp{false, false, false};
            std::array<uint32_t, 3> sp_ids{0u, 0u, 0u};
            for (size_t k = 0u; k < 3u; ++k) {
                const auto cit = col.scalar_u32_consts.find(ids[k]);
                if (cit == col.scalar_u32_consts.end()) {
                    all_found = false;
                    break;
                }
                vals[k] = cit->second;
                if (const auto sit = col.direct_spec_id_decor.find(ids[k]);
                    sit != col.direct_spec_id_decor.end()) {
                    is_sp[k] = true;
                    sp_ids[k] = sit->second;
                }
            }
            if (all_found) {
                has_local_sz = true;
                local_sz = vals;
                local_sz_is_spec = is_sp;
                local_sz_spec_id = sp_ids;
            }
        };
        if (const auto lit = col.entry_local_sizes.find(ep.func_id); lit != col.entry_local_sizes.end()) {
            has_local_sz = true;
            local_sz = lit->second;
        }
        if (const auto lid_it = col.entry_local_size_ids.find(ep.func_id);
            lid_it != col.entry_local_size_ids.end()) {
            apply_id_triple(lid_it->second);
        }
        if (col.workgroup_size_const_id != 0u) {
            if (const auto wgit = col.composite_3_consts.find(col.workgroup_size_const_id);
                wgit != col.composite_3_consts.end()) {
                apply_id_triple(wgit->second);
            }
        }
        out_use.entry_points.push_back(SpirvEntryPointUse{
            .stage_bit = vk_stage_bit_for_execution_model(ep.exec_model),
            .name = ep.name,
            .used_descriptor_sets = std::move(used_sets),
            .used_bindings = std::move(used_bindings),
            .interface_vars = std::move(ep_iface_vars),
            .input_builtin_components = ep_in_builtin_comps,
            .output_builtin_components = ep_out_builtin_comps,
            .clip_distance_count = ep_clip_count,
            .cull_distance_count = ep_cull_count,
            .has_invalid_interface_decor = ep_invalid_iface,
            .uses_push_constants = uses_pc,
            .writes_point_size = ep_writes_point_size,
            .has_local_size = has_local_sz,
            .local_size = local_sz,
            .local_size_is_spec = local_sz_is_spec,
            .local_size_spec_id = local_sz_spec_id,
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
    uint32_t target_vk_api_version,
    bool allow_bda) noexcept {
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
        if ((words[1] & 0xFF0000FFu) != 0u) {
            out.diagnostic = "Invalid SPIR-V version encoding (reserved bytes non-zero)";
            return out;
        }
        if (words[3] == 0u || words[3] > kMaxGuestSpirvIdBound) {
            out.diagnostic = "SPIR-V ID bound out of allowed range (1..65536)";
            return out;
        }
        if (words[4] != 0u) {
            out.diagnostic = "Invalid SPIR-V instruction schema (word 4 must be 0)";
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
        if (out.valid && !allow_bda) {
            constexpr uint32_t kSpvCapPhysicalStorageBufferAddresses = 5347u;
            for (uint32_t cap : out.static_use.capabilities) {
                if (cap == kSpvCapPhysicalStorageBufferAddresses) {
                    out.valid = false;
                    out.diagnostic = "SPIR-V PhysicalStorageBufferAddresses rejected (BDA disabled)";
                    break;
                }
            }
        }
    } catch (...) {
        out.valid = false;
        out.diagnostic = "Unexpected exception during SPIR-V validation";
    }
    return out;
}

} // namespace qiv::gfx

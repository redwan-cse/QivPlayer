// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Real Linux Vulkan 1.3 + Mesa Lavapipe + VK_LAYER_KHRONOS_validation integration & F1 security test.
// Drives QivPlayer's exact production VulkanWireDecoder + VulkanResourceTable + vulkan_cmd_replay +
// SPIRV-Tools validator + QivVkCmdRecorder against a live software Vulkan 1.3 ICD and fails on ANY
// Khronos validation error or leaked handle.

#include "lavapipe_fixture.hpp"
#include "gfx/vulkan_cmd_replay.hpp"
#include "gfx/vulkan_wire_decoder.hpp"
#include "gfx/vulkan_wire_recorder.hpp"
#include "hardware/qiv/vulkan/vk_cmd_recorder.hpp"
#include "vk_qiv_opcodes.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace {

[[noreturn]] void check_fail(const char* expr, int line) noexcept {
    std::fprintf(stderr, "[linux_vk_lavapipe_test] CHECK FAILED at line %d: %s\n", line, expr);
    std::abort();
}

#define VK_CHECK(cond)                     \
    do {                                   \
        if (!(cond)) {                     \
            check_fail(#cond, __LINE__);   \
        }                                  \
    } while (0)

std::atomic<uint64_t> g_validation_errors{0ULL};

VKAPI_ATTR VkBool32 VKAPI_CALL debug_utils_cb(
    VkDebugUtilsMessageSeverityFlagBitsEXT severity,
    VkDebugUtilsMessageTypeFlagsEXT types,
    const VkDebugUtilsMessengerCallbackDataEXT* data,
    void*) noexcept {
    const char* msg = (data != nullptr && data->pMessage != nullptr) ? data->pMessage : "(null)";
    if ((severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) != 0u &&
        (types & VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT) != 0u) {
        g_validation_errors.fetch_add(1ULL, std::memory_order_acq_rel);
        std::fprintf(stderr, "[Lavapipe][ValidationERROR] %s\n", msg);
    } else if ((severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT) != 0u &&
               (types & VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT) != 0u) {
        std::fprintf(stderr, "[Lavapipe][ValidationWARN] %s\n", msg);
    }
    return VK_FALSE;
}

qiv::gfx::VulkanWireRecorder* g_seed_recorder = nullptr;

struct ScopedSeedDump {
    qiv::gfx::VulkanWireRecorder rec;
    qiv::gfx::VulkanWireRecorder* prev = nullptr;
    explicit ScopedSeedDump(const char* name) {
        if (const char* dir = std::getenv("QIV_VK_DUMP_SEEDS_DIR"); dir != nullptr && dir[0] != '\0') {
            rec = qiv::gfx::VulkanWireRecorder::open_file(std::filesystem::path(dir) / name);
            prev = g_seed_recorder;
            g_seed_recorder = &rec;
        }
    }
    ~ScopedSeedDump() {
        if (g_seed_recorder == &rec) {
            rec.flush();
            g_seed_recorder = prev;
        }
    }
};

QivVkReplyHeader dispatch_and_open(
    qiv::gfx::VulkanWireDecoder& dec,
    const std::vector<uint8_t>& pkt,
    std::vector<uint8_t>& raw_reply,
    std::optional<qiv::gfx::VkWireReader>& out_reader) {
    if (g_seed_recorder != nullptr && g_seed_recorder->is_open()) {
        (void)g_seed_recorder->record(pkt);
    }
    raw_reply.clear();
    const bool ok = dec.dispatch_packet(pkt, raw_reply);
    VK_CHECK(ok);
    QivVkReplyHeader rh{};
    out_reader = qiv::gfx::VkWireReader::open_reply(raw_reply, rh);
    VK_CHECK(out_reader.has_value());
    return rh;
}

std::vector<uint32_t> make_compute_double_plus_seven_spirv() {
    // buf.values[gl_GlobalInvocationID.x] = buf.values[gl_GlobalInvocationID.x] * 2u + 7u;
    return {
        0x07230203u, 0x00010000u, 0x000D000Bu, 0x00000022u, 0x00000000u, 0x00020011u, 0x00000001u, 0x0006000Bu,
        0x00000001u, 0x4C534C47u, 0x6474732Eu, 0x3035342Eu, 0x00000000u, 0x0003000Eu, 0x00000000u, 0x00000001u,
        0x0006000Fu, 0x00000005u, 0x00000004u, 0x6E69616Du, 0x00000000u, 0x0000000Bu, 0x00060010u, 0x00000004u,
        0x00000011u, 0x00000001u, 0x00000001u, 0x00000001u, 0x00030003u, 0x00000002u, 0x000001C2u, 0x000A0004u,
        0x475F4C47u, 0x4C474F4Fu, 0x70635F45u, 0x74735F70u, 0x5F656C79u, 0x656E696Cu, 0x7269645Fu, 0x69746365u,
        0x00006576u, 0x00080004u, 0x475F4C47u, 0x4C474F4Fu, 0x6E695F45u, 0x64756C63u, 0x69645F65u, 0x74636572u,
        0x00657669u, 0x00040005u, 0x00000004u, 0x6E69616Du, 0x00000000u, 0x00030005u, 0x00000008u, 0x00786469u,
        0x00080005u, 0x0000000Bu, 0x475F6C67u, 0x61626F6Cu, 0x766E496Cu, 0x7461636Fu, 0x496E6F69u, 0x00000044u,
        0x00040005u, 0x00000011u, 0x61746144u, 0x00667542u, 0x00050006u, 0x00000011u, 0x00000000u, 0x756C6176u,
        0x00007365u, 0x00030005u, 0x00000013u, 0x00667562u, 0x00040047u, 0x0000000Bu, 0x0000000Bu, 0x0000001Cu,
        0x00040047u, 0x00000010u, 0x00000006u, 0x00000004u, 0x00030047u, 0x00000011u, 0x00000003u, 0x00050048u,
        0x00000011u, 0x00000000u, 0x00000023u, 0x00000000u, 0x00040047u, 0x00000013u, 0x00000021u, 0x00000000u,
        0x00040047u, 0x00000013u, 0x00000022u, 0x00000000u, 0x00040047u, 0x00000021u, 0x0000000Bu, 0x00000019u,
        0x00020013u, 0x00000002u, 0x00030021u, 0x00000003u, 0x00000002u, 0x00040015u, 0x00000006u, 0x00000020u,
        0x00000000u, 0x00040020u, 0x00000007u, 0x00000007u, 0x00000006u, 0x00040017u, 0x00000009u, 0x00000006u,
        0x00000003u, 0x00040020u, 0x0000000Au, 0x00000001u, 0x00000009u, 0x0004003Bu, 0x0000000Au, 0x0000000Bu,
        0x00000001u, 0x0004002Bu, 0x00000006u, 0x0000000Cu, 0x00000000u, 0x00040020u, 0x0000000Du, 0x00000001u,
        0x00000006u, 0x0003001Du, 0x00000010u, 0x00000006u, 0x0003001Eu, 0x00000011u, 0x00000010u, 0x00040020u,
        0x00000012u, 0x00000002u, 0x00000011u, 0x0004003Bu, 0x00000012u, 0x00000013u, 0x00000002u, 0x00040015u,
        0x00000014u, 0x00000020u, 0x00000001u, 0x0004002Bu, 0x00000014u, 0x00000015u, 0x00000000u, 0x00040020u,
        0x00000018u, 0x00000002u, 0x00000006u, 0x0004002Bu, 0x00000006u, 0x0000001Bu, 0x00000002u, 0x0004002Bu,
        0x00000006u, 0x0000001Du, 0x00000007u, 0x0004002Bu, 0x00000006u, 0x00000020u, 0x00000001u, 0x0006002Cu,
        0x00000009u, 0x00000021u, 0x00000020u, 0x00000020u, 0x00000020u, 0x00050036u, 0x00000002u, 0x00000004u,
        0x00000000u, 0x00000003u, 0x000200F8u, 0x00000005u, 0x0004003Bu, 0x00000007u, 0x00000008u, 0x00000007u,
        0x00050041u, 0x0000000Du, 0x0000000Eu, 0x0000000Bu, 0x0000000Cu, 0x0004003Du, 0x00000006u, 0x0000000Fu,
        0x0000000Eu, 0x0003003Eu, 0x00000008u, 0x0000000Fu, 0x0004003Du, 0x00000006u, 0x00000016u, 0x00000008u,
        0x0004003Du, 0x00000006u, 0x00000017u, 0x00000008u, 0x00060041u, 0x00000018u, 0x00000019u, 0x00000013u,
        0x00000015u, 0x00000017u, 0x0004003Du, 0x00000006u, 0x0000001Au, 0x00000019u, 0x00050084u, 0x00000006u,
        0x0000001Cu, 0x0000001Au, 0x0000001Bu, 0x00050080u, 0x00000006u, 0x0000001Eu, 0x0000001Cu, 0x0000001Du,
        0x00060041u, 0x00000018u, 0x0000001Fu, 0x00000013u, 0x00000015u, 0x00000016u, 0x0003003Eu, 0x0000001Fu,
        0x0000001Eu, 0x000100FDu, 0x00010038u,
    };
}

} // namespace

int main() {
    auto fixture = std::make_unique<qiv::test::LavapipeFixture>(
        &debug_utils_cb, nullptr, "QivPlayerLinuxLavapipeCI");
    auto& vk = fixture->vk;
    auto& phys_props = fixture->phys_props;
    auto& en12 = fixture->en12;
    auto& live_handles = fixture->live_handles;
    auto& reg = fixture->reg;
    auto& sync_thread = *fixture->sync_thread;
    auto& svc = fixture->svc;

    // -------------------------------------------------------------------------
    // 1. Handshake version & opcode-table hash checks (positive + fail-closed negative)
    // -------------------------------------------------------------------------
    {
        qiv::gfx::VulkanWireDecoder bad_dec(svc);
        std::vector<uint8_t> rep;
        std::optional<qiv::gfx::VkWireReader> rr;
        qiv::gfx::VkWireWriter w;
        QivVkHandshakeRequest bad_hs{};
        bad_hs.opcode_table_hash ^= 1ULL;
        VK_CHECK(w.write_pod(bad_hs));
        const auto rh = dispatch_and_open(
            bad_dec, w.finish_packet(QIV_VK_OP_QIV_QUERY_HOST_CAPS, 1ULL), rep, rr);
        VK_CHECK(rh.vk_result == VK_ERROR_INCOMPATIBLE_DRIVER);
        VK_CHECK(bad_dec.session_poisoned());
        bad_dec.destroy_all();
    }

    // -------------------------------------------------------------------------
    // 2. Real Vulkan Compute Pipeline + Sync2 + Readback on Lavapipe
    // -------------------------------------------------------------------------
    {
        ScopedSeedDump seed_dump("seed_lavapipe_compute_sync2.bin");
        qiv::gfx::VulkanWireDecoder dec(svc);
        std::vector<uint8_t> rep;
        std::optional<qiv::gfx::VkWireReader> rr;
        uint64_t seq = 1ULL;

        // Valid handshake
        {
            qiv::gfx::VkWireWriter w;
            const QivVkHandshakeRequest hs{};
            VK_CHECK(w.write_pod(hs));
            VK_CHECK(dispatch_and_open(dec, w.finish_packet(QIV_VK_OP_QIV_QUERY_HOST_CAPS, seq++), rep, rr).vk_result == VK_SUCCESS);
            QivVkHostCapsPayload caps{};
            VK_CHECK(rr->read_pod(caps));
            VK_CHECK(caps.wire_protocol_version == QIV_VK_WIRE_PROTOCOL_VERSION);
            VK_CHECK(caps.opcode_table_hash == QIV_VK_OPCODE_TABLE_HASH);
        }

        auto create_buf = [&](uint64_t bytes, uint32_t usage) -> uint64_t {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(usage));
            VK_CHECK(w.write_pod<uint64_t>(bytes));
            VK_CHECK(w.write_pod<uint32_t>(VK_SHARING_MODE_EXCLUSIVE));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(dispatch_and_open(dec, w.finish_packet(QIV_VK_OP_vkCreateBuffer, seq++), rep, rr).vk_result == VK_SUCCESS);
            uint64_t id = 0ULL;
            VK_CHECK(rr->read_pod(id));
            return id;
        };
        auto get_buf_req_size = [&](uint64_t buf_id) -> uint64_t {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint64_t>(buf_id));
            VK_CHECK(dispatch_and_open(dec, w.finish_packet(QIV_VK_OP_vkGetBufferMemoryRequirements, seq++), rep, rr).vk_result == VK_SUCCESS);
            uint64_t sz = 0ULL;
            VK_CHECK(rr->read_pod(sz));
            return sz;
        };
        auto alloc_mem = [&](uint64_t bytes, uint32_t guest_type) -> uint64_t {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint64_t>(bytes));
            VK_CHECK(w.write_pod<uint32_t>(guest_type));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint64_t>(0ULL));
            VK_CHECK(dispatch_and_open(dec, w.finish_packet(QIV_VK_OP_vkAllocateMemory, seq++), rep, rr).vk_result == VK_SUCCESS);
            uint64_t id = 0ULL;
            VK_CHECK(rr->read_pod(id));
            return id;
        };
        auto bind_buf = [&](uint64_t buf_id, uint64_t mem_id, uint64_t off) {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint64_t>(buf_id));
            VK_CHECK(w.write_pod<uint64_t>(mem_id));
            VK_CHECK(w.write_pod<uint64_t>(off));
            VK_CHECK(dispatch_and_open(dec, w.finish_packet(QIV_VK_OP_vkBindBufferMemory, seq++), rep, rr).vk_result == VK_SUCCESS);
        };

        constexpr uint32_t kElems = 64u;
        constexpr uint64_t kBytes = kElems * sizeof(uint32_t);
        const uint64_t src_buf = create_buf(kBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
        const uint64_t src_mem = alloc_mem(std::max<uint64_t>(4096ULL, get_buf_req_size(src_buf)), 1u);
        bind_buf(src_buf, src_mem, 0ULL);

        const uint64_t dst_buf = create_buf(kBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
        const uint64_t dst_mem = alloc_mem(std::max<uint64_t>(4096ULL, get_buf_req_size(dst_buf)), 1u);
        bind_buf(dst_buf, dst_mem, 0ULL);

        std::array<uint32_t, kElems> input{};
        for (uint32_t i = 0u; i < kElems; ++i) {
            input[i] = 10u + i;
        }
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint64_t>(src_mem));
            VK_CHECK(w.write_pod<uint64_t>(0ULL));
            VK_CHECK(w.write_bytes(input.data(), kBytes));
            VK_CHECK(dispatch_and_open(dec, w.finish_packet(QIV_VK_OP_QIV_MEMORY_UPLOAD, seq++), rep, rr).vk_result == VK_SUCCESS);
        }

        const auto spv = make_compute_double_plus_seven_spirv();
        uint64_t mod_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_bytes(spv.data(), spv.size() * sizeof(uint32_t)));
            VK_CHECK(dispatch_and_open(dec, w.finish_packet(QIV_VK_OP_vkCreateShaderModule, seq++), rep, rr).vk_result == VK_SUCCESS);
            VK_CHECK(rr->read_pod(mod_id));
        }

        uint64_t dsl_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(VK_DESCRIPTOR_TYPE_STORAGE_BUFFER));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_pod<uint32_t>(VK_SHADER_STAGE_COMPUTE_BIT));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(dispatch_and_open(dec, w.finish_packet(QIV_VK_OP_vkCreateDescriptorSetLayout, seq++), rep, rr).vk_result == VK_SUCCESS);
            VK_CHECK(rr->read_pod(dsl_id));
        }
        uint64_t pl_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_array<uint64_t>(std::array<uint64_t, 1>{dsl_id}));
            VK_CHECK(w.write_array<qiv::gfx::vk_wire::WirePushConstantRange>(nullptr, 0u));
            VK_CHECK(dispatch_and_open(dec, w.finish_packet(QIV_VK_OP_vkCreatePipelineLayout, seq++), rep, rr).vk_result == VK_SUCCESS);
            VK_CHECK(rr->read_pod(pl_id));
        }
        uint64_t dp_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(2u));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            qiv::gfx::vk_wire::WireDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2u};
            VK_CHECK(w.write_array<qiv::gfx::vk_wire::WireDescriptorPoolSize>(std::array{ps}));
            VK_CHECK(dispatch_and_open(dec, w.finish_packet(QIV_VK_OP_vkCreateDescriptorPool, seq++), rep, rr).vk_result == VK_SUCCESS);
            VK_CHECK(rr->read_pod(dp_id));
        }
        uint64_t ds_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint64_t>(dp_id));
            VK_CHECK(w.write_array<uint64_t>(std::array<uint64_t, 1>{dsl_id}));
            VK_CHECK(dispatch_and_open(dec, w.finish_packet(QIV_VK_OP_vkAllocateDescriptorSets, seq++), rep, rr).vk_result == VK_SUCCESS);
            auto ids = rr->read_array<uint64_t>(4u);
            VK_CHECK(ids.has_value() && ids->size() == 1u);
            ds_id = (*ids)[0];
        }
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_pod<uint64_t>(ds_id));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_pod<uint32_t>(VK_DESCRIPTOR_TYPE_STORAGE_BUFFER));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            qiv::gfx::vk_wire::WireDescriptorBufferInfo bi{src_buf, 0ULL, kBytes};
            VK_CHECK(w.write_pod(bi));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(dispatch_and_open(dec, w.finish_packet(QIV_VK_OP_vkUpdateDescriptorSets, seq++), rep, rr).vk_result == VK_SUCCESS);
        }
        // 2b. S2.1: VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT must not poison session
        if (fixture->en13.pipelineCreationCacheControl == VK_TRUE) {
            const uint32_t handles_before = live_handles.load(std::memory_order_acquire);
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint64_t>(0ULL));
            VK_CHECK(w.write_pod<uint32_t>(2u));
            const std::array<uint32_t, 2> pipe_flags = {
                0u, static_cast<uint32_t>(VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT)};
            for (uint32_t idx = 0u; idx < 2u; ++idx) {
                VK_CHECK(w.write_pod<uint32_t>(pipe_flags[idx]));
                VK_CHECK(w.write_pod<uint32_t>(0u));
                VK_CHECK(w.write_pod<uint32_t>(VK_SHADER_STAGE_COMPUTE_BIT));
                VK_CHECK(w.write_pod<uint64_t>(mod_id));
                VK_CHECK(w.write_string("main"));
                VK_CHECK(w.write_pod<uint32_t>(0u));
                VK_CHECK(w.write_pod<uint64_t>(pl_id));
                VK_CHECK(w.write_pod<uint64_t>(0ULL));
                VK_CHECK(w.write_pod<int32_t>(-1));
            }
            const auto rh = dispatch_and_open(
                dec, w.finish_packet(QIV_VK_OP_vkCreateComputePipelines, seq++), rep, rr);
            VK_CHECK(rh.vk_result == VK_SUCCESS || rh.vk_result == VK_PIPELINE_COMPILE_REQUIRED);
            VK_CHECK(!dec.session_poisoned());
            auto ids = rr->read_array<uint64_t>(4u);
            VK_CHECK(ids.has_value() && ids->size() == 2u);
            VK_CHECK((*ids)[0] != 0ULL);
            const uint32_t created_count = ((*ids)[1] != 0ULL) ? 2u : 1u;
            VK_CHECK(live_handles.load(std::memory_order_acquire) == handles_before + created_count);
            for (uint64_t pid : *ids) {
                if (pid != 0ULL) {
                    qiv::gfx::VkWireWriter dw;
                    VK_CHECK(dw.write_pod<uint64_t>(pid));
                    VK_CHECK(dispatch_and_open(
                        dec, dw.finish_packet(QIV_VK_OP_vkDestroyPipeline, seq++), rep, rr).vk_result == VK_SUCCESS);
                }
            }
            VK_CHECK(live_handles.load(std::memory_order_acquire) == handles_before);
        }

        uint64_t pipe_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint64_t>(0ULL));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(VK_SHADER_STAGE_COMPUTE_BIT));
            VK_CHECK(w.write_pod<uint64_t>(mod_id));
            VK_CHECK(w.write_string("main"));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint64_t>(pl_id));
            VK_CHECK(w.write_pod<uint64_t>(0ULL));
            VK_CHECK(w.write_pod<int32_t>(-1));
            VK_CHECK(dispatch_and_open(dec, w.finish_packet(QIV_VK_OP_vkCreateComputePipelines, seq++), rep, rr).vk_result == VK_SUCCESS);
            auto ids = rr->read_array<uint64_t>(4u);
            VK_CHECK(ids.has_value() && ids->size() == 1u);
            pipe_id = (*ids)[0];
        }

        uint64_t cpool_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(dispatch_and_open(dec, w.finish_packet(QIV_VK_OP_vkCreateCommandPool, seq++), rep, rr).vk_result == VK_SUCCESS);
            VK_CHECK(rr->read_pod(cpool_id));
        }
        uint64_t cb_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint64_t>(cpool_id));
            VK_CHECK(w.write_pod<uint32_t>(VK_COMMAND_BUFFER_LEVEL_PRIMARY));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(dispatch_and_open(dec, w.finish_packet(QIV_VK_OP_vkAllocateCommandBuffers, seq++), rep, rr).vk_result == VK_SUCCESS);
            auto ids = rr->read_array<uint64_t>(4u);
            VK_CHECK(ids.has_value() && ids->size() == 1u);
            cb_id = (*ids)[0];
        }
        uint64_t fence_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(dispatch_and_open(dec, w.finish_packet(QIV_VK_OP_vkCreateFence, seq++), rep, rr).vk_result == VK_SUCCESS);
            VK_CHECK(rr->read_pod(fence_id));
        }

        // Record compute + sync2 barrier + copyBuffer2 via QivVkCmdRecorder
        qiv::vk::QivVkCmdRecorder rec;
        VK_CHECK(rec.begin(VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr));
        rec.cmd_bind_pipeline(VK_PIPELINE_BIND_POINT_COMPUTE, reinterpret_cast<VkPipeline>(static_cast<uintptr_t>(pipe_id)));
        const VkDescriptorSet dsh = reinterpret_cast<VkDescriptorSet>(static_cast<uintptr_t>(ds_id));
        rec.cmd_bind_descriptor_sets(
            VK_PIPELINE_BIND_POINT_COMPUTE,
            reinterpret_cast<VkPipelineLayout>(static_cast<uintptr_t>(pl_id)),
            0u, 1u, &dsh, 0u, nullptr);
        rec.cmd_dispatch(kElems, 1u, 1u);

        VkBufferMemoryBarrier2 bmb{};
        bmb.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2;
        bmb.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        bmb.srcAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT;
        bmb.dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
        bmb.dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
        bmb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bmb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bmb.buffer = reinterpret_cast<VkBuffer>(static_cast<uintptr_t>(src_buf));
        bmb.offset = 0ULL;
        bmb.size = kBytes;
        VkDependencyInfo dep{};
        dep.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        dep.bufferMemoryBarrierCount = 1u;
        dep.pBufferMemoryBarriers = &bmb;
        rec.cmd_pipeline_barrier2(&dep);

        VkBufferCopy2 region{};
        region.sType = VK_STRUCTURE_TYPE_BUFFER_COPY_2;
        region.size = kBytes;
        VkCopyBufferInfo2 copy2{};
        copy2.sType = VK_STRUCTURE_TYPE_COPY_BUFFER_INFO_2;
        copy2.srcBuffer = reinterpret_cast<VkBuffer>(static_cast<uintptr_t>(src_buf));
        copy2.dstBuffer = reinterpret_cast<VkBuffer>(static_cast<uintptr_t>(dst_buf));
        copy2.regionCount = 1u;
        copy2.pRegions = &region;
        rec.cmd_copy_buffer2(&copy2);

        VK_CHECK(rec.end());
        const auto blob = rec.build_blob_packet(cb_id, seq++);
        VK_CHECK(!blob.empty());
        VK_CHECK(dispatch_and_open(dec, blob, rep, rr).vk_result == VK_SUCCESS);

        // Submit via vkQueueSubmit2
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_pod<uint64_t>(fence_id));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_array<qiv::gfx::vk_wire::WireSemaphoreSubmitInfo>(nullptr, 0u));
            qiv::gfx::vk_wire::WireCommandBufferSubmitInfo cbi{cb_id, 0u, 0u};
            VK_CHECK(w.write_array<qiv::gfx::vk_wire::WireCommandBufferSubmitInfo>(std::array{cbi}));
            VK_CHECK(w.write_array<qiv::gfx::vk_wire::WireSemaphoreSubmitInfo>(nullptr, 0u));
            VK_CHECK(dispatch_and_open(dec, w.finish_packet(QIV_VK_OP_vkQueueSubmit2, seq++), rep, rr).vk_result == VK_SUCCESS);
        }
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_array<uint64_t>(std::array<uint64_t, 1>{fence_id}));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_pod<uint64_t>(5000ULL * 1000ULL * 1000ULL));
            VK_CHECK(dispatch_and_open(dec, w.finish_packet(QIV_VK_OP_vkWaitForFences, seq++), rep, rr).vk_result == VK_SUCCESS);
        }
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint64_t>(dst_mem));
            VK_CHECK(w.write_pod<uint64_t>(0ULL));
            VK_CHECK(w.write_pod<uint64_t>(kBytes));
            VK_CHECK(dispatch_and_open(dec, w.finish_packet(QIV_VK_OP_QIV_MEMORY_DOWNLOAD, seq++), rep, rr).vk_result == VK_SUCCESS);
            std::span<const uint8_t> dl;
            VK_CHECK(rr->read_bytes(dl));
            VK_CHECK(dl.size() == kBytes);
            std::array<uint32_t, kElems> out_vals{};
            std::memcpy(out_vals.data(), dl.data(), kBytes);
            for (uint32_t i = 0u; i < kElems; ++i) {
                VK_CHECK(out_vals[i] == (input[i] * 2u + 7u));
            }
        }

        // ---------------------------------------------------------------------
        // 3. Real Vulkan 1.3 Dynamic Rendering Clear + Image->Buffer Readback
        // ---------------------------------------------------------------------
        constexpr uint32_t kDim = 16u;
        constexpr uint64_t kImgBytes = kDim * kDim * 4u;
        uint64_t img_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(VK_IMAGE_TYPE_2D));
            VK_CHECK(w.write_pod<uint32_t>(VK_FORMAT_R8G8B8A8_UNORM));
            VK_CHECK(w.write_pod<uint32_t>(kDim));
            VK_CHECK(w.write_pod<uint32_t>(kDim));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_pod<uint32_t>(VK_SAMPLE_COUNT_1_BIT));
            VK_CHECK(w.write_pod<uint32_t>(VK_IMAGE_TILING_OPTIMAL));
            VK_CHECK(w.write_pod<uint32_t>(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT));
            VK_CHECK(w.write_pod<uint32_t>(VK_SHARING_MODE_EXCLUSIVE));
            VK_CHECK(w.write_pod<uint32_t>(VK_IMAGE_LAYOUT_UNDEFINED));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(dispatch_and_open(dec, w.finish_packet(QIV_VK_OP_vkCreateImage, seq++), rep, rr).vk_result == VK_SUCCESS);
            VK_CHECK(rr->read_pod(img_id));
        }
        uint64_t img_mem = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint64_t>(img_id));
            VK_CHECK(dispatch_and_open(dec, w.finish_packet(QIV_VK_OP_vkGetImageMemoryRequirements, seq++), rep, rr).vk_result == VK_SUCCESS);
            uint64_t req_sz = 0ULL;
            VK_CHECK(rr->read_pod(req_sz));
            img_mem = alloc_mem(std::max<uint64_t>(4096ULL, req_sz), 0u);
            qiv::gfx::VkWireWriter bw;
            VK_CHECK(bw.write_pod<uint64_t>(img_id));
            VK_CHECK(bw.write_pod<uint64_t>(img_mem));
            VK_CHECK(bw.write_pod<uint64_t>(0ULL));
            VK_CHECK(dispatch_and_open(dec, bw.finish_packet(QIV_VK_OP_vkBindImageMemory, seq++), rep, rr).vk_result == VK_SUCCESS);
        }
        uint64_t iv_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint64_t>(img_id));
            VK_CHECK(w.write_pod<uint32_t>(VK_IMAGE_VIEW_TYPE_2D));
            VK_CHECK(w.write_pod<uint32_t>(VK_FORMAT_R8G8B8A8_UNORM));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(VK_IMAGE_ASPECT_COLOR_BIT));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(dispatch_and_open(dec, w.finish_packet(QIV_VK_OP_vkCreateImageView, seq++), rep, rr).vk_result == VK_SUCCESS);
            VK_CHECK(rr->read_pod(iv_id));
        }
        const uint64_t rb_buf = create_buf(kImgBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
        const uint64_t rb_mem = alloc_mem(std::max<uint64_t>(4096ULL, get_buf_req_size(rb_buf)), 1u);
        bind_buf(rb_buf, rb_mem, 0ULL);

        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_array<uint64_t>(std::array<uint64_t, 1>{fence_id}));
            VK_CHECK(dispatch_and_open(dec, w.finish_packet(QIV_VK_OP_vkResetFences, seq++), rep, rr).vk_result == VK_SUCCESS);
        }

        qiv::vk::QivVkCmdRecorder grec;
        VK_CHECK(grec.begin(VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr));
        VkImageMemoryBarrier2 to_att{};
        to_att.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        to_att.srcStageMask = VK_PIPELINE_STAGE_2_NONE;
        to_att.dstStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        to_att.dstAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
        to_att.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        to_att.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        to_att.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        to_att.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        to_att.image = reinterpret_cast<VkImage>(static_cast<uintptr_t>(img_id));
        to_att.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
        VkDependencyInfo gdep1{};
        gdep1.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        gdep1.imageMemoryBarrierCount = 1u;
        gdep1.pImageMemoryBarriers = &to_att;
        grec.cmd_pipeline_barrier2(&gdep1);

        VkRenderingAttachmentInfo color_att{};
        color_att.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        color_att.imageView = reinterpret_cast<VkImageView>(static_cast<uintptr_t>(iv_id));
        color_att.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        color_att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        color_att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        color_att.clearValue.color.float32[0] = 0.25f;
        color_att.clearValue.color.float32[1] = 0.50f;
        color_att.clearValue.color.float32[2] = 1.00f;
        color_att.clearValue.color.float32[3] = 1.00f;
        VkRenderingInfo ri{};
        ri.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
        ri.renderArea = {{0, 0}, {kDim, kDim}};
        ri.layerCount = 1u;
        ri.colorAttachmentCount = 1u;
        ri.pColorAttachments = &color_att;
        grec.cmd_begin_rendering(&ri);
        grec.cmd_end_rendering();

        VkImageMemoryBarrier2 to_src = to_att;
        to_src.srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        to_src.srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
        to_src.dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
        to_src.dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
        to_src.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        to_src.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        VkDependencyInfo gdep2{};
        gdep2.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        gdep2.imageMemoryBarrierCount = 1u;
        gdep2.pImageMemoryBarriers = &to_src;
        grec.cmd_pipeline_barrier2(&gdep2);

        VkBufferImageCopy bic{};
        bic.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
        bic.imageExtent = {kDim, kDim, 1u};
        grec.cmd_copy_image_to_buffer(
            reinterpret_cast<VkImage>(static_cast<uintptr_t>(img_id)),
            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            reinterpret_cast<VkBuffer>(static_cast<uintptr_t>(rb_buf)),
            1u, &bic);

        VK_CHECK(grec.end());
        const auto gblob = grec.build_blob_packet(cb_id, seq++);
        VK_CHECK(dispatch_and_open(dec, gblob, rep, rr).vk_result == VK_SUCCESS);

        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_pod<uint64_t>(fence_id));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_array<qiv::gfx::vk_wire::WireSemaphoreSubmitInfo>(nullptr, 0u));
            qiv::gfx::vk_wire::WireCommandBufferSubmitInfo cbi{cb_id, 0u, 0u};
            VK_CHECK(w.write_array<qiv::gfx::vk_wire::WireCommandBufferSubmitInfo>(std::array{cbi}));
            VK_CHECK(w.write_array<qiv::gfx::vk_wire::WireSemaphoreSubmitInfo>(nullptr, 0u));
            VK_CHECK(dispatch_and_open(dec, w.finish_packet(QIV_VK_OP_vkQueueSubmit2, seq++), rep, rr).vk_result == VK_SUCCESS);
        }
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_array<uint64_t>(std::array<uint64_t, 1>{fence_id}));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_pod<uint64_t>(5000ULL * 1000ULL * 1000ULL));
            VK_CHECK(dispatch_and_open(dec, w.finish_packet(QIV_VK_OP_vkWaitForFences, seq++), rep, rr).vk_result == VK_SUCCESS);
        }
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint64_t>(rb_mem));
            VK_CHECK(w.write_pod<uint64_t>(0ULL));
            VK_CHECK(w.write_pod<uint64_t>(kImgBytes));
            VK_CHECK(dispatch_and_open(dec, w.finish_packet(QIV_VK_OP_QIV_MEMORY_DOWNLOAD, seq++), rep, rr).vk_result == VK_SUCCESS);
            std::span<const uint8_t> dl;
            VK_CHECK(rr->read_bytes(dl));
            VK_CHECK(dl.size() == kImgBytes);
            for (size_t i = 0u; i < kImgBytes; i += 4u) {
                VK_CHECK(std::abs(static_cast<int>(dl[i + 0u]) - 64) <= 2);
                VK_CHECK(std::abs(static_cast<int>(dl[i + 1u]) - 128) <= 2);
                VK_CHECK(std::abs(static_cast<int>(dl[i + 2u]) - 255) <= 2);
                VK_CHECK(dl[i + 3u] == 255u);
            }
        }

        // Deferred parent destruction test against real Lavapipe + Khronos Validation Layer:
        // Free memory while bound to image, destroy image while bound to view -> 0 validation errors!
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint64_t>(img_mem));
            VK_CHECK(dispatch_and_open(dec, w.finish_packet(QIV_VK_OP_vkFreeMemory, seq++), rep, rr).vk_result == VK_SUCCESS);
        }
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint64_t>(img_id));
            VK_CHECK(dispatch_and_open(dec, w.finish_packet(QIV_VK_OP_vkDestroyImage, seq++), rep, rr).vk_result == VK_SUCCESS);
        }
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint64_t>(iv_id));
            VK_CHECK(dispatch_and_open(dec, w.finish_packet(QIV_VK_OP_vkDestroyImageView, seq++), rep, rr).vk_result == VK_SUCCESS);
        }

        dec.destroy_all();
    }

    // -------------------------------------------------------------------------
    // 4. F1 Security Negative Probes under Khronos Validation (0 validation errors!)
    // -------------------------------------------------------------------------
    // 4a. Malformed SPIR-V blocked by host SPIRV-Tools before vkCreateShaderModule
    {
        qiv::gfx::VulkanWireDecoder neg(svc);
        std::vector<uint8_t> rep;
        std::optional<qiv::gfx::VkWireReader> rr;
        auto bad_spv = make_compute_double_plus_seven_spirv();
        bad_spv[5] = 0xDEADBEEFu;
        qiv::gfx::VkWireWriter w;
        VK_CHECK(w.write_pod<uint32_t>(0u));
        VK_CHECK(w.write_bytes(bad_spv.data(), bad_spv.size() * sizeof(uint32_t)));
        VK_CHECK(dispatch_and_open(neg, w.finish_packet(QIV_VK_OP_vkCreateShaderModule, 1ULL), rep, rr).vk_result ==
                 VK_ERROR_INITIALIZATION_FAILED);
        VK_CHECK(neg.session_poisoned());
        neg.destroy_all();
    }

    // 3b. S2.2: Cross-session host-visible memory zeroing (session A writes 0x5A & frees, session B reads zeros)
    {
        constexpr uint64_t kZeroBytes = 65536ULL;
        {
            qiv::gfx::VulkanWireDecoder sess_a(svc);
            std::vector<uint8_t> rep;
            std::optional<qiv::gfx::VkWireReader> rr;
            uint64_t seq = 1ULL;
            qiv::gfx::VkWireWriter aw;
            VK_CHECK(aw.write_pod<uint64_t>(kZeroBytes));
            VK_CHECK(aw.write_pod<uint32_t>(1u));
            VK_CHECK(aw.write_pod<uint32_t>(0u));
            VK_CHECK(aw.write_pod<uint64_t>(0ULL));
            VK_CHECK(dispatch_and_open(sess_a, aw.finish_packet(QIV_VK_OP_vkAllocateMemory, seq++), rep, rr).vk_result ==
                     VK_SUCCESS);
            uint64_t mem_a = 0ULL;
            VK_CHECK(rr->read_pod(mem_a));
            VK_CHECK(mem_a != 0ULL);

            std::vector<uint8_t> pattern(static_cast<size_t>(kZeroBytes), 0x5Au);
            qiv::gfx::VkWireWriter uw;
            VK_CHECK(uw.write_pod<uint64_t>(mem_a));
            VK_CHECK(uw.write_pod<uint64_t>(0ULL));
            VK_CHECK(uw.write_bytes(pattern));
            VK_CHECK(dispatch_and_open(sess_a, uw.finish_packet(QIV_VK_OP_QIV_MEMORY_UPLOAD, seq++), rep, rr).vk_result ==
                     VK_SUCCESS);

            qiv::gfx::VkWireWriter fw;
            VK_CHECK(fw.write_pod<uint64_t>(mem_a));
            VK_CHECK(dispatch_and_open(sess_a, fw.finish_packet(QIV_VK_OP_vkFreeMemory, seq++), rep, rr).vk_result ==
                     VK_SUCCESS);
            sess_a.destroy_all();
        }
        {
            qiv::gfx::VulkanWireDecoder sess_b(svc);
            std::vector<uint8_t> rep;
            std::optional<qiv::gfx::VkWireReader> rr;
            uint64_t seq = 1ULL;
            qiv::gfx::VkWireWriter aw;
            VK_CHECK(aw.write_pod<uint64_t>(kZeroBytes));
            VK_CHECK(aw.write_pod<uint32_t>(1u));
            VK_CHECK(aw.write_pod<uint32_t>(0u));
            VK_CHECK(aw.write_pod<uint64_t>(0ULL));
            VK_CHECK(dispatch_and_open(sess_b, aw.finish_packet(QIV_VK_OP_vkAllocateMemory, seq++), rep, rr).vk_result ==
                     VK_SUCCESS);
            uint64_t mem_b = 0ULL;
            VK_CHECK(rr->read_pod(mem_b));
            VK_CHECK(mem_b != 0ULL);

            qiv::gfx::VkWireWriter dw;
            VK_CHECK(dw.write_pod<uint64_t>(mem_b));
            VK_CHECK(dw.write_pod<uint64_t>(0ULL));
            VK_CHECK(dw.write_pod<uint64_t>(kZeroBytes));
            VK_CHECK(dispatch_and_open(sess_b, dw.finish_packet(QIV_VK_OP_QIV_MEMORY_DOWNLOAD, seq++), rep, rr).vk_result ==
                     VK_SUCCESS);
            std::span<const uint8_t> dl;
            VK_CHECK(rr->read_bytes(dl));
            VK_CHECK(dl.size() == kZeroBytes);
            for (uint8_t b : dl) {
                VK_CHECK(b == 0u);
            }
            sess_b.destroy_all();
        }
    }

    // 3c. S2.3: Submit a command buffer referencing a buffer + memory, then immediately destroy
    //     both while the submit is in flight (WITHOUT waiting for the fence first). Under
    //     VK_LAYER_KHRONOS_validation, retiring until last_use_serial completes yields 0 validation
    //     errors and 0 leaked handles.
    {
        qiv::gfx::VulkanWireDecoder s23_dec(svc);
        std::vector<uint8_t> rep;
        std::optional<qiv::gfx::VkWireReader> rr;
        uint64_t seq = 1ULL;

        uint64_t b_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(VK_BUFFER_USAGE_TRANSFER_DST_BIT));
            VK_CHECK(w.write_pod<uint64_t>(4096ULL));
            VK_CHECK(w.write_pod<uint32_t>(VK_SHARING_MODE_EXCLUSIVE));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(dispatch_and_open(s23_dec, w.finish_packet(QIV_VK_OP_vkCreateBuffer, seq++), rep, rr).vk_result ==
                     VK_SUCCESS);
            VK_CHECK(rr->read_pod(b_id));
        }
        uint64_t m_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint64_t>(b_id));
            VK_CHECK(dispatch_and_open(s23_dec, w.finish_packet(QIV_VK_OP_vkGetBufferMemoryRequirements, seq++), rep, rr).vk_result ==
                     VK_SUCCESS);
            uint64_t rsz = 0ULL;
            VK_CHECK(rr->read_pod(rsz));

            qiv::gfx::VkWireWriter mw;
            VK_CHECK(mw.write_pod<uint64_t>(std::max<uint64_t>(4096ULL, rsz)));
            VK_CHECK(mw.write_pod<uint32_t>(0u));
            VK_CHECK(mw.write_pod<uint32_t>(0u));
            VK_CHECK(mw.write_pod<uint64_t>(0ULL));
            VK_CHECK(dispatch_and_open(s23_dec, mw.finish_packet(QIV_VK_OP_vkAllocateMemory, seq++), rep, rr).vk_result ==
                     VK_SUCCESS);
            VK_CHECK(rr->read_pod(m_id));

            qiv::gfx::VkWireWriter bw;
            VK_CHECK(bw.write_pod<uint64_t>(b_id));
            VK_CHECK(bw.write_pod<uint64_t>(m_id));
            VK_CHECK(bw.write_pod<uint64_t>(0ULL));
            VK_CHECK(dispatch_and_open(s23_dec, bw.finish_packet(QIV_VK_OP_vkBindBufferMemory, seq++), rep, rr).vk_result ==
                     VK_SUCCESS);
        }
        uint64_t cp = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(dispatch_and_open(s23_dec, w.finish_packet(QIV_VK_OP_vkCreateCommandPool, seq++), rep, rr).vk_result ==
                     VK_SUCCESS);
            VK_CHECK(rr->read_pod(cp));
        }
        uint64_t cb = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint64_t>(cp));
            VK_CHECK(w.write_pod<uint32_t>(VK_COMMAND_BUFFER_LEVEL_PRIMARY));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(dispatch_and_open(s23_dec, w.finish_packet(QIV_VK_OP_vkAllocateCommandBuffers, seq++), rep, rr).vk_result ==
                     VK_SUCCESS);
            auto ids = rr->read_array<uint64_t>(4u);
            VK_CHECK(ids.has_value() && ids->size() == 1u);
            cb = (*ids)[0];
        }
        qiv::vk::QivVkCmdRecorder rec;
        VK_CHECK(rec.begin(VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr));
        rec.cmd_fill_buffer(reinterpret_cast<VkBuffer>(static_cast<uintptr_t>(b_id)), 0ULL, 4096ULL, 0xCAFEu);
        VK_CHECK(rec.end());
        VK_CHECK(dispatch_and_open(s23_dec, rec.build_blob_packet(cb, seq++), rep, rr).vk_result == VK_SUCCESS);

        // Submit WITHOUT waiting for fence, then immediately destroy buffer + memory!
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_pod<uint64_t>(0ULL));
            VK_CHECK(w.write_pod<uint64_t>(0ULL));
            VK_CHECK(w.write_pod<uint64_t>(0ULL));
            VK_CHECK(w.write_array<uint64_t>(std::array<uint64_t, 1>{cb}));
            VK_CHECK(w.write_pod<uint64_t>(0ULL));
            VK_CHECK(w.write_pod<uint8_t>(0u));
            VK_CHECK(dispatch_and_open(s23_dec, w.finish_packet(QIV_VK_OP_vkQueueSubmit, seq++), rep, rr).vk_result ==
                     VK_SUCCESS);
        }
        {
            qiv::gfx::VkWireWriter dw;
            VK_CHECK(dw.write_pod<uint64_t>(b_id));
            VK_CHECK(dispatch_and_open(s23_dec, dw.finish_packet(QIV_VK_OP_vkDestroyBuffer, seq++), rep, rr).vk_result ==
                     VK_SUCCESS);
        }
        {
            qiv::gfx::VkWireWriter fw;
            VK_CHECK(fw.write_pod<uint64_t>(m_id));
            VK_CHECK(dispatch_and_open(s23_dec, fw.finish_packet(QIV_VK_OP_vkFreeMemory, seq++), rep, rr).vk_result ==
                     VK_SUCCESS);
        }
        const uint64_t sub_serial = s23_dec.resource_table().last_sync_serial();
        VK_CHECK(sub_serial > 0ULL);
        VK_CHECK(sync_thread.wait_for_serial(sub_serial, 5000u));
        // Send a no-op packet to drain retire queue before teardown.
        {
            qiv::gfx::VkWireWriter nw;
            VK_CHECK(nw.write_pod<uint64_t>(0ULL));
            VK_CHECK(dispatch_and_open(s23_dec, nw.finish_packet(QIV_VK_OP_vkDestroyFence, seq++), rep, rr).vk_result ==
                     VK_SUCCESS);
        }
        VK_CHECK(s23_dec.resource_table().retire_queue_size() == 0u);
        s23_dec.destroy_all();
    }

    // 4b. Out-of-bounds vkCmdCopyBuffer blocked before host command buffer recording
    {
        qiv::gfx::VulkanWireDecoder neg(svc);
        std::vector<uint8_t> rep;
        std::optional<qiv::gfx::VkWireReader> rr;
        uint64_t seq = 1ULL;

        auto make_bound_buf = [&](uint64_t bytes) -> uint64_t {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT));
            VK_CHECK(w.write_pod<uint64_t>(bytes));
            VK_CHECK(w.write_pod<uint32_t>(VK_SHARING_MODE_EXCLUSIVE));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(dispatch_and_open(neg, w.finish_packet(QIV_VK_OP_vkCreateBuffer, seq++), rep, rr).vk_result == VK_SUCCESS);
            uint64_t bid = 0ULL;
            VK_CHECK(rr->read_pod(bid));

            qiv::gfx::VkWireWriter rw;
            VK_CHECK(rw.write_pod<uint64_t>(bid));
            VK_CHECK(dispatch_and_open(neg, rw.finish_packet(QIV_VK_OP_vkGetBufferMemoryRequirements, seq++), rep, rr).vk_result == VK_SUCCESS);
            uint64_t rsz = 0ULL;
            VK_CHECK(rr->read_pod(rsz));

            qiv::gfx::VkWireWriter mw;
            VK_CHECK(mw.write_pod<uint64_t>(std::max<uint64_t>(4096ULL, rsz)));
            VK_CHECK(mw.write_pod<uint32_t>(1u));
            VK_CHECK(mw.write_pod<uint32_t>(0u));
            VK_CHECK(mw.write_pod<uint64_t>(0ULL));
            VK_CHECK(dispatch_and_open(neg, mw.finish_packet(QIV_VK_OP_vkAllocateMemory, seq++), rep, rr).vk_result == VK_SUCCESS);
            uint64_t mid = 0ULL;
            VK_CHECK(rr->read_pod(mid));

            qiv::gfx::VkWireWriter bw;
            VK_CHECK(bw.write_pod<uint64_t>(bid));
            VK_CHECK(bw.write_pod<uint64_t>(mid));
            VK_CHECK(bw.write_pod<uint64_t>(0ULL));
            VK_CHECK(dispatch_and_open(neg, bw.finish_packet(QIV_VK_OP_vkBindBufferMemory, seq++), rep, rr).vk_result == VK_SUCCESS);
            return bid;
        };

        const uint64_t b1 = make_bound_buf(256ULL);
        const uint64_t b2 = make_bound_buf(256ULL);
        uint64_t cp = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(dispatch_and_open(neg, w.finish_packet(QIV_VK_OP_vkCreateCommandPool, seq++), rep, rr).vk_result == VK_SUCCESS);
            VK_CHECK(rr->read_pod(cp));
        }
        uint64_t cb = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint64_t>(cp));
            VK_CHECK(w.write_pod<uint32_t>(VK_COMMAND_BUFFER_LEVEL_PRIMARY));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(dispatch_and_open(neg, w.finish_packet(QIV_VK_OP_vkAllocateCommandBuffers, seq++), rep, rr).vk_result == VK_SUCCESS);
            auto ids = rr->read_array<uint64_t>(4u);
            VK_CHECK(ids.has_value() && ids->size() == 1u);
            cb = (*ids)[0];
        }

        qiv::vk::QivVkCmdRecorder bad_rec;
        VK_CHECK(bad_rec.begin(VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr));
        VkBufferCopy oob_cpy{0ULL, 0ULL, 512ULL}; // > 256 B!
        bad_rec.cmd_copy_buffer(
            reinterpret_cast<VkBuffer>(static_cast<uintptr_t>(b1)),
            reinterpret_cast<VkBuffer>(static_cast<uintptr_t>(b2)),
            1u, &oob_cpy);
        VK_CHECK(bad_rec.end());
        const auto bad_blob = bad_rec.build_blob_packet(cb, seq++);
        VK_CHECK(dispatch_and_open(neg, bad_blob, rep, rr).vk_result == VK_ERROR_INITIALIZATION_FAILED);
        VK_CHECK(neg.session_poisoned());
        neg.destroy_all();
    }

    // -------------------------------------------------------------------------
    // 4b. S2.5 Commit 1 Lavapipe Negative Check: invalid draw/dispatch never reach driver
    // -------------------------------------------------------------------------
    {
        auto test_bad_record = [&](auto&& emit_fn) {
            qiv::gfx::VulkanWireDecoder neg(svc);
            uint64_t seq = 1ULL;
            std::vector<uint8_t> rep;
            std::optional<qiv::gfx::VkWireReader> rr;

            uint64_t cp = 0ULL;
            {
                qiv::gfx::VkWireWriter w;
                VK_CHECK(w.write_pod<uint32_t>(VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT));
                VK_CHECK(w.write_pod<uint32_t>(0u));
                VK_CHECK(dispatch_and_open(neg, w.finish_packet(QIV_VK_OP_vkCreateCommandPool, seq++), rep, rr).vk_result ==
                         VK_SUCCESS);
                VK_CHECK(rr->read_pod(cp));
            }
            uint64_t cb = 0ULL;
            {
                qiv::gfx::VkWireWriter w;
                VK_CHECK(w.write_pod<uint64_t>(cp));
                VK_CHECK(w.write_pod<uint32_t>(VK_COMMAND_BUFFER_LEVEL_PRIMARY));
                VK_CHECK(w.write_pod<uint32_t>(1u));
                VK_CHECK(dispatch_and_open(neg, w.finish_packet(QIV_VK_OP_vkAllocateCommandBuffers, seq++), rep, rr).vk_result ==
                         VK_SUCCESS);
                auto ids = rr->read_array<uint64_t>(4u);
                VK_CHECK(ids.has_value() && ids->size() == 1u);
                cb = (*ids)[0];
            }
            qiv::vk::QivVkCmdRecorder bad_rec;
            VK_CHECK(bad_rec.begin(VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr));
            emit_fn(bad_rec);
            VK_CHECK(bad_rec.end());
            VK_CHECK(dispatch_and_open(neg, bad_rec.build_blob_packet(cb, seq++), rep, rr).vk_result ==
                     VK_ERROR_INITIALIZATION_FAILED);
            VK_CHECK(neg.session_poisoned());
            neg.destroy_all();
        };

        test_bad_record([](qiv::vk::QivVkCmdRecorder& r) { r.cmd_draw(3u, 1u, 0u, 0u); });
        test_bad_record([](qiv::vk::QivVkCmdRecorder& r) { r.cmd_dispatch(1u, 1u, 1u); });
    }

    // -------------------------------------------------------------------------
    // 4c. S2.5 Commit 3 Lavapipe Check: SPIR-V static descriptor-set use & layout compat
    // -------------------------------------------------------------------------
    {
        auto make_set01_compute_spirv = [](bool call_set1_helper) -> std::vector<uint32_t> {
            std::vector<uint32_t> w = {
                0x07230203u, 0x00010000u, 0u, 32u, 0u,
                (2u << 16) | 17u, 1u,
                (3u << 16) | 14u, 0u, 1u,
                (5u << 16) | 15u, 5u, 4u, 0x6E69616Du, 0u,
                (6u << 16) | 16u, 4u, 17u, 1u, 1u, 1u,
                (3u << 16) | 71u, 7u, 2u,
                (5u << 16) | 72u, 7u, 0u, 35u, 0u,
                (4u << 16) | 71u, 9u, 34u, 0u,
                (4u << 16) | 71u, 9u, 33u, 0u,
                (4u << 16) | 71u, 10u, 34u, 1u,
                (4u << 16) | 71u, 10u, 33u, 0u,
                (2u << 16) | 19u, 1u,
                (3u << 16) | 33u, 2u, 1u,
                (4u << 16) | 21u, 5u, 32u, 0u,
                (4u << 16) | 43u, 5u, 6u, 0u,
                (3u << 16) | 30u, 7u, 5u,
                (4u << 16) | 32u, 8u, 2u, 7u,
                (4u << 16) | 32u, 11u, 2u, 5u,
                (4u << 16) | 59u, 8u, 9u, 2u,
                (4u << 16) | 59u, 8u, 10u, 2u,
                (5u << 16) | 54u, 1u, 12u, 0u, 2u,
                (2u << 16) | 248u, 13u,
                (5u << 16) | 65u, 11u, 14u, 10u, 6u,
                (4u << 16) | 61u, 5u, 15u, 14u,
                (1u << 16) | 253u,
                (1u << 16) | 56u,
                (5u << 16) | 54u, 1u, 4u, 0u, 2u,
                (2u << 16) | 248u, 16u,
                (5u << 16) | 65u, 11u, 17u, 9u, 6u,
                (4u << 16) | 61u, 5u, 18u, 17u,
            };
            if (call_set1_helper) {
                w.insert(w.end(), {(4u << 16) | 57u, 1u, 19u, 12u});
            }
            w.insert(w.end(), {(1u << 16) | 253u, (1u << 16) | 56u});
            return w;
        };

        auto run_lavapipe_ds_case = [&](bool call_helper, bool bind_set1, bool expect_ok) {
            qiv::gfx::VulkanWireDecoder ds_dec(svc);
            uint64_t seq = 1ULL;
            std::vector<uint8_t> rep;
            std::optional<qiv::gfx::VkWireReader> rr;

            auto make_ubo = [&]() -> uint64_t {
                qiv::gfx::VkWireWriter w;
                VK_CHECK(w.write_pod<uint32_t>(0u));
                VK_CHECK(w.write_pod<uint32_t>(VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT));
                VK_CHECK(w.write_pod<uint64_t>(256ULL));
                VK_CHECK(w.write_pod<uint32_t>(VK_SHARING_MODE_EXCLUSIVE));
                VK_CHECK(w.write_pod<uint32_t>(0u));
                VK_CHECK(dispatch_and_open(ds_dec, w.finish_packet(QIV_VK_OP_vkCreateBuffer, seq++), rep, rr).vk_result ==
                         VK_SUCCESS);
                uint64_t bid = 0ULL;
                VK_CHECK(rr->read_pod(bid));
                qiv::gfx::VkWireWriter rw;
                VK_CHECK(rw.write_pod<uint64_t>(bid));
                VK_CHECK(dispatch_and_open(ds_dec, rw.finish_packet(QIV_VK_OP_vkGetBufferMemoryRequirements, seq++), rep, rr).vk_result ==
                         VK_SUCCESS);
                uint64_t rsz = 0ULL;
                VK_CHECK(rr->read_pod(rsz));
                qiv::gfx::VkWireWriter mw;
                VK_CHECK(mw.write_pod<uint64_t>(std::max<uint64_t>(4096ULL, rsz)));
                VK_CHECK(mw.write_pod<uint32_t>(1u));
                VK_CHECK(mw.write_pod<uint32_t>(0u));
                VK_CHECK(mw.write_pod<uint64_t>(0ULL));
                VK_CHECK(dispatch_and_open(ds_dec, mw.finish_packet(QIV_VK_OP_vkAllocateMemory, seq++), rep, rr).vk_result ==
                         VK_SUCCESS);
                uint64_t mid = 0ULL;
                VK_CHECK(rr->read_pod(mid));
                qiv::gfx::VkWireWriter bw;
                VK_CHECK(bw.write_pod<uint64_t>(bid));
                VK_CHECK(bw.write_pod<uint64_t>(mid));
                VK_CHECK(bw.write_pod<uint64_t>(0ULL));
                VK_CHECK(dispatch_and_open(ds_dec, bw.finish_packet(QIV_VK_OP_vkBindBufferMemory, seq++), rep, rr).vk_result ==
                         VK_SUCCESS);
                return bid;
            };

            const uint64_t ubo0 = make_ubo();
            const uint64_t ubo1 = make_ubo();

            auto make_dsl = [&]() -> uint64_t {
                qiv::gfx::VkWireWriter w;
                VK_CHECK(w.write_pod<uint32_t>(0u));
                VK_CHECK(w.write_pod<uint32_t>(1u));
                VK_CHECK(w.write_pod<uint32_t>(0u));
                VK_CHECK(w.write_pod<uint32_t>(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER));
                VK_CHECK(w.write_pod<uint32_t>(1u));
                VK_CHECK(w.write_pod<uint32_t>(VK_SHADER_STAGE_COMPUTE_BIT));
                VK_CHECK(w.write_pod<uint32_t>(0u));
                VK_CHECK(dispatch_and_open(ds_dec, w.finish_packet(QIV_VK_OP_vkCreateDescriptorSetLayout, seq++), rep, rr).vk_result ==
                         VK_SUCCESS);
                uint64_t id = 0ULL;
                VK_CHECK(rr->read_pod(id));
                return id;
            };
            const uint64_t dsl0 = make_dsl();
            const uint64_t dsl1 = make_dsl();
            const uint64_t dsl1_equal = make_dsl(); // distinct ID, identical def

            uint64_t pl = 0ULL;
            {
                qiv::gfx::VkWireWriter w;
                VK_CHECK(w.write_pod<uint32_t>(0u));
                const std::array<uint64_t, 2> dsls = {dsl0, dsl1};
                VK_CHECK(w.write_array<uint64_t>(dsls));
                VK_CHECK(w.write_array<qiv::gfx::vk_wire::WirePushConstantRange>(nullptr, 0u));
                VK_CHECK(dispatch_and_open(ds_dec, w.finish_packet(QIV_VK_OP_vkCreatePipelineLayout, seq++), rep, rr).vk_result ==
                         VK_SUCCESS);
                VK_CHECK(rr->read_pod(pl));
            }
            uint64_t dp = 0ULL;
            {
                qiv::gfx::VkWireWriter w;
                VK_CHECK(w.write_pod<uint32_t>(0u));
                VK_CHECK(w.write_pod<uint32_t>(4u));
                VK_CHECK(w.write_pod<uint32_t>(0u));
                const std::array<qiv::gfx::vk_wire::WireDescriptorPoolSize, 1> ps = {{
                    {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 4u},
                }};
                VK_CHECK(w.write_array<qiv::gfx::vk_wire::WireDescriptorPoolSize>(ps));
                VK_CHECK(dispatch_and_open(ds_dec, w.finish_packet(QIV_VK_OP_vkCreateDescriptorPool, seq++), rep, rr).vk_result ==
                         VK_SUCCESS);
                VK_CHECK(rr->read_pod(dp));
            }
            uint64_t set0 = 0ULL;
            uint64_t set1 = 0ULL;
            {
                qiv::gfx::VkWireWriter w;
                VK_CHECK(w.write_pod<uint64_t>(dp));
                const std::array<uint64_t, 2> alloc_dsls = {dsl0, dsl1_equal};
                VK_CHECK(w.write_array<uint64_t>(alloc_dsls));
                VK_CHECK(dispatch_and_open(ds_dec, w.finish_packet(QIV_VK_OP_vkAllocateDescriptorSets, seq++), rep, rr).vk_result ==
                         VK_SUCCESS);
                auto ids = rr->read_array<uint64_t>(4u);
                VK_CHECK(ids.has_value() && ids->size() == 2u);
                set0 = (*ids)[0];
                set1 = (*ids)[1];
            }
            // Write UBOs into set0 and set1 so Lavapipe validation sees valid descriptors.
            {
                qiv::gfx::VkWireWriter w;
                VK_CHECK(w.write_pod<uint32_t>(2u));
                const std::array<std::pair<uint64_t, uint64_t>, 2> pairs = {{{set0, ubo0}, {set1, ubo1}}};
                for (const auto& [sid, bid] : pairs) {
                    VK_CHECK(w.write_pod<uint64_t>(sid));
                    VK_CHECK(w.write_pod<uint32_t>(0u));
                    VK_CHECK(w.write_pod<uint32_t>(0u));
                    VK_CHECK(w.write_pod<uint32_t>(1u));
                    VK_CHECK(w.write_pod<uint32_t>(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER));
                    VK_CHECK(w.write_pod<uint32_t>(1u)); // buffer payload
                    VK_CHECK(w.write_pod(qiv::gfx::vk_wire::WireDescriptorBufferInfo{bid, 0ULL, 256ULL}));
                }
                VK_CHECK(w.write_pod<uint32_t>(0u));
                VK_CHECK(dispatch_and_open(ds_dec, w.finish_packet(QIV_VK_OP_vkUpdateDescriptorSets, seq++), rep, rr).vk_result ==
                         VK_SUCCESS);
            }
            uint64_t sm = 0ULL;
            {
                const auto spv = make_set01_compute_spirv(call_helper);
                qiv::gfx::VkWireWriter w;
                VK_CHECK(w.write_pod<uint32_t>(0u));
                VK_CHECK(w.write_bytes(reinterpret_cast<const uint8_t*>(spv.data()), spv.size() * sizeof(uint32_t)));
                VK_CHECK(dispatch_and_open(ds_dec, w.finish_packet(QIV_VK_OP_vkCreateShaderModule, seq++), rep, rr).vk_result ==
                         VK_SUCCESS);
                VK_CHECK(rr->read_pod(sm));
            }
            uint64_t pipe = 0ULL;
            {
                qiv::gfx::VkWireWriter w;
                VK_CHECK(w.write_pod<uint64_t>(0ULL));
                VK_CHECK(w.write_pod<uint32_t>(1u));
                VK_CHECK(w.write_pod<uint32_t>(0u));
                VK_CHECK(w.write_pod<uint32_t>(0u));
                VK_CHECK(w.write_pod<uint32_t>(VK_SHADER_STAGE_COMPUTE_BIT));
                VK_CHECK(w.write_pod<uint64_t>(sm));
                VK_CHECK(w.write_string("main"));
                VK_CHECK(w.write_pod<uint32_t>(0u));
                VK_CHECK(w.write_pod<uint64_t>(pl));
                VK_CHECK(w.write_pod<uint64_t>(0ULL));
                VK_CHECK(w.write_pod<int32_t>(-1));
                VK_CHECK(dispatch_and_open(ds_dec, w.finish_packet(QIV_VK_OP_vkCreateComputePipelines, seq++), rep, rr).vk_result ==
                         VK_SUCCESS);
                auto ids = rr->read_array<uint64_t>(4u);
                VK_CHECK(ids.has_value() && ids->size() == 1u);
                pipe = (*ids)[0];
            }
            uint64_t cp = 0ULL;
            {
                qiv::gfx::VkWireWriter w;
                VK_CHECK(w.write_pod<uint32_t>(VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT));
                VK_CHECK(w.write_pod<uint32_t>(0u));
                VK_CHECK(dispatch_and_open(ds_dec, w.finish_packet(QIV_VK_OP_vkCreateCommandPool, seq++), rep, rr).vk_result ==
                         VK_SUCCESS);
                VK_CHECK(rr->read_pod(cp));
            }
            uint64_t cb = 0ULL;
            {
                qiv::gfx::VkWireWriter w;
                VK_CHECK(w.write_pod<uint64_t>(cp));
                VK_CHECK(w.write_pod<uint32_t>(VK_COMMAND_BUFFER_LEVEL_PRIMARY));
                VK_CHECK(w.write_pod<uint32_t>(1u));
                VK_CHECK(dispatch_and_open(ds_dec, w.finish_packet(QIV_VK_OP_vkAllocateCommandBuffers, seq++), rep, rr).vk_result ==
                         VK_SUCCESS);
                auto ids = rr->read_array<uint64_t>(4u);
                VK_CHECK(ids.has_value() && ids->size() == 1u);
                cb = (*ids)[0];
            }

            qiv::vk::QivVkCmdRecorder rec;
            VK_CHECK(rec.begin(VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr));
            rec.cmd_bind_pipeline(VK_PIPELINE_BIND_POINT_COMPUTE, reinterpret_cast<VkPipeline>(static_cast<uintptr_t>(pipe)));
            const std::array<VkDescriptorSet, 2> sets = {
                reinterpret_cast<VkDescriptorSet>(static_cast<uintptr_t>(set0)),
                reinterpret_cast<VkDescriptorSet>(static_cast<uintptr_t>(set1)),
            };
            rec.cmd_bind_descriptor_sets(
                VK_PIPELINE_BIND_POINT_COMPUTE,
                reinterpret_cast<VkPipelineLayout>(static_cast<uintptr_t>(pl)),
                0u, bind_set1 ? 2u : 1u, sets.data(), 0u, nullptr);
            rec.cmd_dispatch(1u, 1u, 1u);
            VK_CHECK(rec.end());

            const auto rh = dispatch_and_open(ds_dec, rec.build_blob_packet(cb, seq++), rep, rr);
            if (expect_ok) {
                VK_CHECK(rh.vk_result == VK_SUCCESS);
                qiv::gfx::VkWireWriter sw;
                VK_CHECK(sw.write_pod<uint32_t>(1u));
                VK_CHECK(sw.write_pod<uint64_t>(0ULL));
                VK_CHECK(sw.write_pod<uint64_t>(0ULL));
                VK_CHECK(sw.write_pod<uint64_t>(0ULL));
                VK_CHECK(sw.write_array<uint64_t>(std::array<uint64_t, 1>{cb}));
                VK_CHECK(sw.write_pod<uint64_t>(0ULL));
                VK_CHECK(sw.write_pod<uint8_t>(0u));
                VK_CHECK(dispatch_and_open(ds_dec, sw.finish_packet(QIV_VK_OP_vkQueueSubmit, seq++), rep, rr).vk_result ==
                         VK_SUCCESS);
                VK_CHECK(sync_thread.wait_for_serial(ds_dec.resource_table().last_sync_serial(), 5000u));
            } else {
                VK_CHECK(rh.vk_result == VK_ERROR_INITIALIZATION_FAILED);
                VK_CHECK(ds_dec.session_poisoned());
            }
            ds_dec.destroy_all();
        };

        run_lavapipe_ds_case(false, false, true);  // set 1 unused -> runs cleanly on Lavapipe without set 1 bound
        run_lavapipe_ds_case(true, true, true);    // set 1 used via helper + bound via equal-def distinct dsl -> OK
        run_lavapipe_ds_case(true, false, false);  // set 1 used via helper + omitted -> blocked before Lavapipe
    }

    // -------------------------------------------------------------------------
    // 4d. S2.6 Lavapipe Check: Timeline wait-before-signal parks cleanly and
    //     completes after vkSignalSemaphore with 0 validation errors.
    // -------------------------------------------------------------------------
    {
        ScopedSeedDump seed_dump("seed_lavapipe_timeline_sem.bin");
        qiv::gfx::VulkanWireDecoder sem_dec(svc);
        uint64_t seq = 1ULL;
        std::vector<uint8_t> rep;
        std::optional<qiv::gfx::VkWireReader> rr;

        uint64_t tsem = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(VK_SEMAPHORE_TYPE_TIMELINE));
            VK_CHECK(w.write_pod<uint64_t>(0ULL));
            VK_CHECK(dispatch_and_open(sem_dec, w.finish_packet(QIV_VK_OP_vkCreateSemaphore, seq++), rep, rr).vk_result ==
                     VK_SUCCESS);
            VK_CHECK(rr->read_pod(tsem));
        }
        uint64_t cp = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(dispatch_and_open(sem_dec, w.finish_packet(QIV_VK_OP_vkCreateCommandPool, seq++), rep, rr).vk_result ==
                     VK_SUCCESS);
            VK_CHECK(rr->read_pod(cp));
        }
        uint64_t cb = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint64_t>(cp));
            VK_CHECK(w.write_pod<uint32_t>(VK_COMMAND_BUFFER_LEVEL_PRIMARY));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(dispatch_and_open(sem_dec, w.finish_packet(QIV_VK_OP_vkAllocateCommandBuffers, seq++), rep, rr).vk_result ==
                     VK_SUCCESS);
            auto ids = rr->read_array<uint64_t>(4u);
            VK_CHECK(ids.has_value() && ids->size() == 1u);
            cb = (*ids)[0];
        }
        {
            qiv::vk::QivVkCmdRecorder rec;
            VK_CHECK(rec.begin(VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr));
            VK_CHECK(rec.end());
            VK_CHECK(dispatch_and_open(sem_dec, rec.build_blob_packet(cb, seq++), rep, rr).vk_result == VK_SUCCESS);
        }

        // Submit waiting on tsem >= 2 (unpromised) and signaling tsem = 3 -> parked!
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_pod<uint64_t>(0ULL));
            VK_CHECK(w.write_array<uint64_t>(std::array<uint64_t, 1>{tsem}));
            VK_CHECK(w.write_array<uint32_t>(std::array<uint32_t, 1>{VK_PIPELINE_STAGE_ALL_COMMANDS_BIT}));
            VK_CHECK(w.write_array<uint64_t>(std::array<uint64_t, 1>{cb}));
            VK_CHECK(w.write_array<uint64_t>(std::array<uint64_t, 1>{tsem}));
            VK_CHECK(w.write_pod<uint8_t>(1u));
            VK_CHECK(w.write_array<uint64_t>(std::array<uint64_t, 1>{2ULL}));
            VK_CHECK(w.write_array<uint64_t>(std::array<uint64_t, 1>{3ULL}));
            VK_CHECK(dispatch_and_open(sem_dec, w.finish_packet(QIV_VK_OP_vkQueueSubmit, seq++), rep, rr).vk_result ==
                     VK_SUCCESS);
        }
        VK_CHECK(sem_dec.resource_table().last_sync_serial() == 0ULL);
        VK_CHECK(sem_dec.resource_table().parked_submits().size() == 1u);

        // Signal tsem = 2 -> releases parked submit -> GPU advances tsem to 3.
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint64_t>(tsem));
            VK_CHECK(w.write_pod<uint64_t>(2ULL));
            VK_CHECK(dispatch_and_open(sem_dec, w.finish_packet(QIV_VK_OP_vkSignalSemaphore, seq++), rep, rr).vk_result ==
                     VK_SUCCESS);
        }
        VK_CHECK(sem_dec.resource_table().parked_submits().empty());
        VK_CHECK(sem_dec.resource_table().last_sync_serial() > 0ULL);
        VK_CHECK(sync_thread.wait_for_serial(sem_dec.resource_table().last_sync_serial(), 5000u));

        // Verify counter reached 3 on Lavapipe!
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint64_t>(tsem));
            VK_CHECK(dispatch_and_open(sem_dec, w.finish_packet(QIV_VK_OP_vkGetSemaphoreCounterValue, seq++), rep, rr).vk_result ==
                     VK_SUCCESS);
            uint64_t counter_val = 0ULL;
            VK_CHECK(rr->read_pod(counter_val));
            VK_CHECK(counter_val == 3ULL);
        }
        sem_dec.destroy_all();
    }

    // -------------------------------------------------------------------------
    // 4e. S2.8 Separate Depth/Stencil Layouts (vkCreateRenderPass2 pNext) on Lavapipe
    // -------------------------------------------------------------------------
    if (en12.separateDepthStencilLayouts == VK_TRUE && vk.vkCreateRenderPass2 != nullptr) {
        ScopedSeedDump seed_dump("seed_lavapipe_rp2_separate_ds.bin");
        qiv::gfx::VulkanWireDecoder ds_dec(svc);
        std::vector<uint8_t> rep;
        std::optional<qiv::gfx::VkWireReader> rr;
        uint64_t seq = 1ULL;

        {
            qiv::gfx::VkWireWriter w;
            const QivVkHandshakeRequest hs{};
            VK_CHECK(w.write_pod(hs));
            VK_CHECK(dispatch_and_open(ds_dec, w.finish_packet(QIV_VK_OP_QIV_QUERY_HOST_CAPS, seq++), rep, rr).vk_result ==
                     VK_SUCCESS);
        }

        // Valid vkCreateRenderPass2 with separate depth (DEPTH_ATTACHMENT_OPTIMAL) and
        // stencil (STENCIL_READ_ONLY_OPTIMAL) layouts via VkAttachmentDescriptionStencilLayout
        // and VkAttachmentReferenceStencilLayout.
        uint64_t rp2_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(0u));
            const std::array<qiv::gfx::vk_wire::WireAttachmentDescription2, 1> atts = {{
                {0u, static_cast<uint32_t>(VK_FORMAT_D32_SFLOAT_S8_UINT), VK_SAMPLE_COUNT_1_BIT,
                 VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE,
                 VK_ATTACHMENT_LOAD_OP_LOAD, VK_ATTACHMENT_STORE_OP_DONT_CARE,
                 VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
                 1u, VK_IMAGE_LAYOUT_STENCIL_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_STENCIL_READ_ONLY_OPTIMAL},
            }};
            VK_CHECK(w.write_array<qiv::gfx::vk_wire::WireAttachmentDescription2>(atts));
            VK_CHECK(w.write_pod<uint32_t>(1u)); // 1 subpass
            VK_CHECK(w.write_pod<uint32_t>(0u)); // sp_flags
            VK_CHECK(w.write_pod<uint32_t>(VK_PIPELINE_BIND_POINT_GRAPHICS));
            VK_CHECK(w.write_pod<uint32_t>(0u)); // view_mask
            VK_CHECK(w.write_pod<uint64_t>(0ULL)); // inputs
            VK_CHECK(w.write_pod<uint64_t>(0ULL)); // colors
            VK_CHECK(w.write_pod<uint64_t>(0ULL)); // resolves
            VK_CHECK(w.write_pod<uint32_t>(1u));   // has_ds
            const qiv::gfx::vk_wire::WireAttachmentRef2 ds_ref{
                0u,
                static_cast<uint32_t>(VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL),
                0u,
                1u,
                static_cast<uint32_t>(VK_IMAGE_LAYOUT_STENCIL_READ_ONLY_OPTIMAL)};
            VK_CHECK(w.write_pod(ds_ref));
            VK_CHECK(w.write_pod<uint32_t>(0u)); // has_ds_resolve
            VK_CHECK(w.write_pod<uint32_t>(0u)); // depth_resolve_mode
            VK_CHECK(w.write_pod<uint32_t>(0u)); // stencil_resolve_mode
            VK_CHECK(w.write_pod(qiv::gfx::vk_wire::WireAttachmentRef2{}));
            VK_CHECK(w.write_pod<uint64_t>(0ULL)); // preserve
            VK_CHECK(w.write_pod<uint64_t>(0ULL)); // deps
            VK_CHECK(w.write_pod<uint64_t>(0ULL)); // correlatedViewMasks
            VK_CHECK(dispatch_and_open(ds_dec, w.finish_packet(QIV_VK_OP_vkCreateRenderPass2, seq++), rep, rr).vk_result ==
                     VK_SUCCESS);
            VK_CHECK(rr->read_pod(rp2_id));
            VK_CHECK(rp2_id != 0ULL);
        }

        // Destroy cleanly.
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint64_t>(rp2_id));
            VK_CHECK(dispatch_and_open(ds_dec, w.finish_packet(QIV_VK_OP_vkDestroyRenderPass, seq++), rep, rr).vk_result ==
                     VK_SUCCESS);
        }
        ds_dec.destroy_all();
    }

    // Teardown real Vulkan device & verify 0 leaked handles and 0 Khronos validation errors.
    const std::string dev_name = phys_props.deviceName;
    const uint32_t leaked = live_handles.load(std::memory_order_acquire);
    const uint64_t leaked_mem = reg->global_memory_bytes.load(std::memory_order_acquire);
    const uint64_t leaked_map = reg->global_mapped_bytes.load(std::memory_order_acquire);
    const uint32_t leaked_gh = reg->global_handles.load(std::memory_order_acquire);
    fixture.reset();

    const uint64_t val_errs = g_validation_errors.load(std::memory_order_acquire);
    VK_CHECK(val_errs == 0ULL);
    VK_CHECK(leaked == 0u);
    VK_CHECK(leaked_mem == 0ULL);
    VK_CHECK(leaked_map == 0ULL);
    VK_CHECK(leaked_gh == 0u);

    std::printf(
        "[Linux VkLavapipe Validation] PASSED (device=%s, compute=64/64, graphics=16x16, f1_neg=OK, "
        "validation_errors=%llu, leaked_handles=%u)\n",
        dev_name.c_str(),
        static_cast<unsigned long long>(val_errs),
        leaked);
    return 0;
}

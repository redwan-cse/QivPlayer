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

std::vector<uint32_t> make_quad_vert_spirv() {
    // layout(location = 0) in vec3 in_pos; layout(location = 1) in vec2 in_uv; layout(location = 0) out vec2 out_uv;
    return {
        0x07230203u, 0x00010000u, 0x000D000Bu, 0x00000021u, 0x00000000u, 0x00020011u, 0x00000001u, 0x0006000Bu,
        0x00000001u, 0x4C534C47u, 0x6474732Eu, 0x3035342Eu, 0x00000000u, 0x0003000Eu, 0x00000000u, 0x00000001u,
        0x0009000Fu, 0x00000000u, 0x00000004u, 0x6E69616Du, 0x00000000u, 0x0000000Du, 0x00000012u, 0x0000001Du,
        0x0000001Fu, 0x00030047u, 0x0000000Bu, 0x00000002u, 0x00050048u, 0x0000000Bu, 0x00000000u, 0x0000000Bu,
        0x00000000u, 0x00050048u, 0x0000000Bu, 0x00000001u, 0x0000000Bu, 0x00000001u, 0x00050048u, 0x0000000Bu,
        0x00000002u, 0x0000000Bu, 0x00000003u, 0x00050048u, 0x0000000Bu, 0x00000003u, 0x0000000Bu, 0x00000004u,
        0x00040047u, 0x00000012u, 0x0000001Eu, 0x00000000u, 0x00040047u, 0x0000001Du, 0x0000001Eu, 0x00000000u,
        0x00040047u, 0x0000001Fu, 0x0000001Eu, 0x00000001u, 0x00020013u, 0x00000002u, 0x00030021u, 0x00000003u,
        0x00000002u, 0x00030016u, 0x00000006u, 0x00000020u, 0x00040017u, 0x00000007u, 0x00000006u, 0x00000004u,
        0x00040015u, 0x00000008u, 0x00000020u, 0x00000000u, 0x0004002Bu, 0x00000008u, 0x00000009u, 0x00000001u,
        0x0004001Cu, 0x0000000Au, 0x00000006u, 0x00000009u, 0x0006001Eu, 0x0000000Bu, 0x00000007u, 0x00000006u,
        0x0000000Au, 0x0000000Au, 0x00040020u, 0x0000000Cu, 0x00000003u, 0x0000000Bu, 0x0004003Bu, 0x0000000Cu,
        0x0000000Du, 0x00000003u, 0x00040015u, 0x0000000Eu, 0x00000020u, 0x00000001u, 0x0004002Bu, 0x0000000Eu,
        0x0000000Fu, 0x00000000u, 0x00040017u, 0x00000010u, 0x00000006u, 0x00000003u, 0x00040020u, 0x00000011u,
        0x00000001u, 0x00000010u, 0x0004003Bu, 0x00000011u, 0x00000012u, 0x00000001u, 0x0004002Bu, 0x00000006u,
        0x00000014u, 0x3F800000u, 0x00040020u, 0x00000019u, 0x00000003u, 0x00000007u, 0x00040017u, 0x0000001Bu,
        0x00000006u, 0x00000002u, 0x00040020u, 0x0000001Cu, 0x00000003u, 0x0000001Bu, 0x0004003Bu, 0x0000001Cu,
        0x0000001Du, 0x00000003u, 0x00040020u, 0x0000001Eu, 0x00000001u, 0x0000001Bu, 0x0004003Bu, 0x0000001Eu,
        0x0000001Fu, 0x00000001u, 0x00050036u, 0x00000002u, 0x00000004u, 0x00000000u, 0x00000003u, 0x000200F8u,
        0x00000005u, 0x0004003Du, 0x00000010u, 0x00000013u, 0x00000012u, 0x00050051u, 0x00000006u, 0x00000015u,
        0x00000013u, 0x00000000u, 0x00050051u, 0x00000006u, 0x00000016u, 0x00000013u, 0x00000001u, 0x00050051u,
        0x00000006u, 0x00000017u, 0x00000013u, 0x00000002u, 0x00070050u, 0x00000007u, 0x00000018u, 0x00000015u,
        0x00000016u, 0x00000017u, 0x00000014u, 0x00050041u, 0x00000019u, 0x0000001Au, 0x0000000Du, 0x0000000Fu,
        0x0003003Eu, 0x0000001Au, 0x00000018u, 0x0004003Du, 0x0000001Bu, 0x00000020u, 0x0000001Fu, 0x0003003Eu,
        0x0000001Du, 0x00000020u, 0x000100FDu, 0x00010038u,
    };
}

std::vector<uint32_t> make_quad_frag_spirv() {
    // layout(set = 0, binding = 0) uniform sampler2D u_tex; layout(location = 0) in vec2 in_uv; out vec4 out_color;
    return {
        0x07230203u, 0x00010000u, 0x000D000Bu, 0x0000001Eu, 0x00000000u, 0x00020011u, 0x00000001u, 0x0006000Bu,
        0x00000001u, 0x4C534C47u, 0x6474732Eu, 0x3035342Eu, 0x00000000u, 0x0003000Eu, 0x00000000u, 0x00000001u,
        0x0007000Fu, 0x00000004u, 0x00000004u, 0x6E69616Du, 0x00000000u, 0x00000011u, 0x00000015u, 0x00030010u,
        0x00000004u, 0x00000007u, 0x00040047u, 0x0000000Du, 0x00000021u, 0x00000000u, 0x00040047u, 0x0000000Du,
        0x00000022u, 0x00000000u, 0x00040047u, 0x00000011u, 0x0000001Eu, 0x00000000u, 0x00040047u, 0x00000015u,
        0x0000001Eu, 0x00000000u, 0x00020013u, 0x00000002u, 0x00030021u, 0x00000003u, 0x00000002u, 0x00030016u,
        0x00000006u, 0x00000020u, 0x00040017u, 0x00000007u, 0x00000006u, 0x00000004u, 0x00090019u, 0x0000000Au,
        0x00000006u, 0x00000001u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000001u, 0x00000000u, 0x0003001Bu,
        0x0000000Bu, 0x0000000Au, 0x00040020u, 0x0000000Cu, 0x00000000u, 0x0000000Bu, 0x0004003Bu, 0x0000000Cu,
        0x0000000Du, 0x00000000u, 0x00040017u, 0x0000000Fu, 0x00000006u, 0x00000002u, 0x00040020u, 0x00000010u,
        0x00000001u, 0x0000000Fu, 0x0004003Bu, 0x00000010u, 0x00000011u, 0x00000001u, 0x00040020u, 0x00000014u,
        0x00000003u, 0x00000007u, 0x0004003Bu, 0x00000014u, 0x00000015u, 0x00000003u, 0x0004002Bu, 0x00000006u,
        0x00000019u, 0x3F800000u, 0x00050036u, 0x00000002u, 0x00000004u, 0x00000000u, 0x00000003u, 0x000200F8u,
        0x00000005u, 0x0004003Du, 0x0000000Bu, 0x0000000Eu, 0x0000000Du, 0x0004003Du, 0x0000000Fu, 0x00000012u,
        0x00000011u, 0x00050057u, 0x00000007u, 0x00000013u, 0x0000000Eu, 0x00000012u, 0x00050051u, 0x00000006u,
        0x0000001Au, 0x00000013u, 0x00000000u, 0x00050051u, 0x00000006u, 0x0000001Bu, 0x00000013u, 0x00000001u,
        0x00050051u, 0x00000006u, 0x0000001Cu, 0x00000013u, 0x00000002u, 0x00070050u, 0x00000007u, 0x0000001Du,
        0x0000001Au, 0x0000001Bu, 0x0000001Cu, 0x00000019u, 0x0003003Eu, 0x00000015u, 0x0000001Du, 0x000100FDu,
        0x00010038u,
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

    // -------------------------------------------------------------------------
    // 5. S6.3 Graphics Pipeline, RenderPass v1/v2, Framebuffers, Descriptors,
    //    Templates, Dynamic States (Core + EDS 1/2), Draws & Secondary CBs
    // -------------------------------------------------------------------------
    {
        ScopedSeedDump seed_dump("seed_lavapipe_graphics_rp_draws.bin");
        qiv::gfx::VulkanWireDecoder gdec(svc);
        std::vector<uint8_t> rep;
        std::optional<qiv::gfx::VkWireReader> rr;
        uint64_t seq = 1ULL;

        auto send_ok = [&](const std::vector<uint8_t>& pkt) {
            VK_CHECK(dispatch_and_open(gdec, pkt, rep, rr).vk_result == VK_SUCCESS);
        };
        auto mk_buf = [&](uint64_t bytes, uint32_t usage) -> uint64_t {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(usage));
            VK_CHECK(w.write_pod<uint64_t>(bytes));
            VK_CHECK(w.write_pod<uint32_t>(VK_SHARING_MODE_EXCLUSIVE));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            send_ok(w.finish_packet(QIV_VK_OP_vkCreateBuffer, seq++));
            uint64_t id = 0ULL;
            VK_CHECK(rr->read_pod(id));
            return id;
        };
        auto mk_mem = [&](uint64_t bytes, uint32_t mtype) -> uint64_t {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint64_t>(bytes));
            VK_CHECK(w.write_pod<uint32_t>(mtype));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint64_t>(0ULL));
            send_ok(w.finish_packet(QIV_VK_OP_vkAllocateMemory, seq++));
            uint64_t id = 0ULL;
            VK_CHECK(rr->read_pod(id));
            return id;
        };
        auto bind_buf_mem = [&](uint64_t buf_id, uint64_t mem_id, uint64_t off) {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint64_t>(buf_id));
            VK_CHECK(w.write_pod<uint64_t>(mem_id));
            VK_CHECK(w.write_pod<uint64_t>(off));
            send_ok(w.finish_packet(QIV_VK_OP_vkBindBufferMemory, seq++));
        };
        auto mk_img = [&](uint32_t fmt, uint32_t w_px, uint32_t h_px, uint32_t samples, uint32_t usage) -> uint64_t {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(VK_IMAGE_TYPE_2D));
            VK_CHECK(w.write_pod<uint32_t>(fmt));
            VK_CHECK(w.write_pod<uint32_t>(w_px));
            VK_CHECK(w.write_pod<uint32_t>(h_px));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_pod<uint32_t>(samples));
            VK_CHECK(w.write_pod<uint32_t>(VK_IMAGE_TILING_OPTIMAL));
            VK_CHECK(w.write_pod<uint32_t>(usage));
            VK_CHECK(w.write_pod<uint32_t>(VK_SHARING_MODE_EXCLUSIVE));
            VK_CHECK(w.write_pod<uint32_t>(VK_IMAGE_LAYOUT_UNDEFINED));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            send_ok(w.finish_packet(QIV_VK_OP_vkCreateImage, seq++));
            uint64_t id = 0ULL;
            VK_CHECK(rr->read_pod(id));
            return id;
        };
        auto alloc_bind_img = [&](uint64_t img_id) -> uint64_t {
            qiv::gfx::VkWireWriter rw;
            VK_CHECK(rw.write_pod<uint64_t>(img_id));
            send_ok(rw.finish_packet(QIV_VK_OP_vkGetImageMemoryRequirements, seq++));
            uint64_t req_sz = 0ULL;
            VK_CHECK(rr->read_pod(req_sz));
            const uint64_t mem_id = mk_mem(std::max<uint64_t>(65536ULL, req_sz), 0u);
            qiv::gfx::VkWireWriter bw;
            VK_CHECK(bw.write_pod<uint64_t>(img_id));
            VK_CHECK(bw.write_pod<uint64_t>(mem_id));
            VK_CHECK(bw.write_pod<uint64_t>(0ULL));
            send_ok(bw.finish_packet(QIV_VK_OP_vkBindImageMemory, seq++));
            return mem_id;
        };
        auto mk_iv = [&](uint64_t img_id, uint32_t fmt, uint32_t aspect) -> uint64_t {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint64_t>(img_id));
            VK_CHECK(w.write_pod<uint32_t>(VK_IMAGE_VIEW_TYPE_2D));
            VK_CHECK(w.write_pod<uint32_t>(fmt));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(aspect));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            send_ok(w.finish_packet(QIV_VK_OP_vkCreateImageView, seq++));
            uint64_t id = 0ULL;
            VK_CHECK(rr->read_pod(id));
            return id;
        };
        auto destroy_h = [&](uint32_t op, uint64_t id) {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint64_t>(id));
            send_ok(w.finish_packet(op, seq++));
        };

        // Handshake
        {
            qiv::gfx::VkWireWriter w;
            const QivVkHandshakeRequest hs{};
            VK_CHECK(w.write_pod(hs));
            send_ok(w.finish_packet(QIV_VK_OP_QIV_QUERY_HOST_CAPS, seq++));
        }

        // Vertex, index, uniform, and uniform texel buffers + BufferView
        const uint64_t vbuf = mk_buf(256ULL, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT);
        const uint64_t ibuf = mk_buf(64ULL, VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT);
        const uint64_t ubuf = mk_buf(256ULL, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
        const uint64_t tbuf = mk_buf(256ULL, VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT);
        const uint64_t bmem = mk_mem(65536ULL, 1u);
        bind_buf_mem(vbuf, bmem, 0ULL);
        bind_buf_mem(ibuf, bmem, 4096ULL);
        bind_buf_mem(ubuf, bmem, 8192ULL);
        bind_buf_mem(tbuf, bmem, 12288ULL);

        struct VertexPosUv {
            float x, y, z, u, v;
        };
        const std::array<VertexPosUv, 3> verts = {{
            {-0.5f, -0.5f, 0.5f, 0.0f, 0.0f},
            {0.5f, -0.5f, 0.5f, 1.0f, 0.0f},
            {0.0f, 0.5f, 0.5f, 0.5f, 1.0f},
        }};
        const std::array<uint16_t, 3> indices = {0u, 1u, 2u};
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint64_t>(bmem));
            VK_CHECK(w.write_pod<uint64_t>(0ULL));
            VK_CHECK(w.write_bytes(verts.data(), sizeof(verts)));
            send_ok(w.finish_packet(QIV_VK_OP_QIV_MEMORY_UPLOAD, seq++));
        }
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint64_t>(bmem));
            VK_CHECK(w.write_pod<uint64_t>(4096ULL));
            VK_CHECK(w.write_bytes(indices.data(), sizeof(indices)));
            send_ok(w.finish_packet(QIV_VK_OP_QIV_MEMORY_UPLOAD, seq++));
        }

        uint64_t bview = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(VK_FORMAT_R32G32B32A32_SFLOAT));
            VK_CHECK(w.write_pod<uint64_t>(tbuf));
            VK_CHECK(w.write_pod<uint64_t>(0ULL));
            VK_CHECK(w.write_pod<uint64_t>(256ULL));
            send_ok(w.finish_packet(QIV_VK_OP_vkCreateBufferView, seq++));
            VK_CHECK(rr->read_pod(bview));
        }

        // Sampled texture, color attachment, depth/stencil attachment, and sampler
        constexpr uint32_t kDim = 16u;
        const uint64_t tex_img = mk_img(
            VK_FORMAT_R8G8B8A8_UNORM, kDim, kDim, VK_SAMPLE_COUNT_1_BIT,
            VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
        const uint64_t tex_mem = alloc_bind_img(tex_img);
        const uint64_t tex_iv = mk_iv(tex_img, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT);

        const uint64_t col_img = mk_img(
            VK_FORMAT_R8G8B8A8_UNORM, kDim, kDim, VK_SAMPLE_COUNT_1_BIT,
            VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
        const uint64_t col_mem = alloc_bind_img(col_img);
        const uint64_t col_iv = mk_iv(col_img, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT);

        const uint64_t ds_img = mk_img(
            VK_FORMAT_D32_SFLOAT_S8_UINT, kDim, kDim, VK_SAMPLE_COUNT_1_BIT,
            VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT);
        const uint64_t ds_mem = alloc_bind_img(ds_img);
        const uint64_t ds_iv = mk_iv(
            ds_img, VK_FORMAT_D32_SFLOAT_S8_UINT, VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);

        uint64_t samp_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(VK_FILTER_LINEAR));
            VK_CHECK(w.write_pod<uint32_t>(VK_FILTER_LINEAR));
            VK_CHECK(w.write_pod<uint32_t>(VK_SAMPLER_MIPMAP_MODE_LINEAR));
            VK_CHECK(w.write_pod<uint32_t>(VK_SAMPLER_ADDRESS_MODE_REPEAT));
            VK_CHECK(w.write_pod<uint32_t>(VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE));
            VK_CHECK(w.write_pod<uint32_t>(VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER));
            VK_CHECK(w.write_pod<float>(0.0f));
            VK_CHECK(w.write_pod<uint32_t>(
                (svc.host_caps.feature_bits & qiv::gfx::kVkFeatSamplerAnisotropy) != 0ULL ? 1u : 0u));
            VK_CHECK(w.write_pod<float>(4.0f));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(VK_COMPARE_OP_ALWAYS));
            VK_CHECK(w.write_pod<float>(0.0f));
            VK_CHECK(w.write_pod<float>(1.0f));
            VK_CHECK(w.write_pod<uint32_t>(VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            send_ok(w.finish_packet(QIV_VK_OP_vkCreateSampler, seq++));
            VK_CHECK(rr->read_pod(samp_id));
        }

        // Descriptor set layout (combined image sampler + UBO + texel buffer + optional inline uniform block)
        const bool has_iub = svc.inline_uniform_block_enabled;
        uint64_t dsl_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(has_iub ? 4u : 3u));
            // binding 0: combined image sampler
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_pod<uint32_t>(VK_SHADER_STAGE_FRAGMENT_BIT));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            // binding 1: uniform buffer
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_pod<uint32_t>(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_pod<uint32_t>(VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            // binding 2: uniform texel buffer
            VK_CHECK(w.write_pod<uint32_t>(2u));
            VK_CHECK(w.write_pod<uint32_t>(VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_pod<uint32_t>(VK_SHADER_STAGE_FRAGMENT_BIT));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            if (has_iub) {
                VK_CHECK(w.write_pod<uint32_t>(3u));
                VK_CHECK(w.write_pod<uint32_t>(VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK));
                VK_CHECK(w.write_pod<uint32_t>(16u));
                VK_CHECK(w.write_pod<uint32_t>(VK_SHADER_STAGE_FRAGMENT_BIT));
                VK_CHECK(w.write_pod<uint32_t>(0u));
            }
            send_ok(w.finish_packet(QIV_VK_OP_vkCreateDescriptorSetLayout, seq++));
            VK_CHECK(rr->read_pod(dsl_id));
        }

        // Pipeline layout with push constant range
        uint64_t pl_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_array<uint64_t>(std::array<uint64_t, 1>{dsl_id}));
            const std::array<qiv::gfx::vk_wire::WirePushConstantRange, 1> pcs = {{
                {VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0u, 16u},
            }};
            VK_CHECK(w.write_array<qiv::gfx::vk_wire::WirePushConstantRange>(pcs));
            send_ok(w.finish_packet(QIV_VK_OP_vkCreatePipelineLayout, seq++));
            VK_CHECK(rr->read_pod(pl_id));
        }

        // Descriptor pool, allocate 2 sets, write + copy, template update, free, and reset second pool
        uint64_t dp_id = 0ULL;
        {
            std::vector<qiv::gfx::vk_wire::WireDescriptorPoolSize> ps = {
                {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 4u},
                {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 4u},
                {VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, 4u},
            };
            if (has_iub) {
                ps.push_back({VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK, 64u});
            }
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT));
            VK_CHECK(w.write_pod<uint32_t>(4u));
            VK_CHECK(w.write_pod<uint32_t>(has_iub ? 4u : 0u));
            VK_CHECK(w.write_array<qiv::gfx::vk_wire::WireDescriptorPoolSize>(ps));
            send_ok(w.finish_packet(QIV_VK_OP_vkCreateDescriptorPool, seq++));
            VK_CHECK(rr->read_pod(dp_id));
        }
        uint64_t ds0 = 0ULL;
        uint64_t ds1 = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint64_t>(dp_id));
            VK_CHECK(w.write_array<uint64_t>(std::array<uint64_t, 2>{dsl_id, dsl_id}));
            send_ok(w.finish_packet(QIV_VK_OP_vkAllocateDescriptorSets, seq++));
            auto ids = rr->read_array<uint64_t>(4u);
            VK_CHECK(ids.has_value() && ids->size() == 2u);
            ds0 = (*ids)[0];
            ds1 = (*ids)[1];
        }
        // Update ds0 with writes (image, buffer, texel view, inline) and copy binding 1 to ds1
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(has_iub ? 4u : 3u));
            // Write 0: image+sampler
            VK_CHECK(w.write_pod<uint64_t>(ds0));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_pod<uint32_t>(VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod(qiv::gfx::vk_wire::WireDescriptorImageInfo{
                samp_id, tex_iv, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0u}));
            // Write 1: UBO
            VK_CHECK(w.write_pod<uint64_t>(ds0));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_pod<uint32_t>(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_pod(qiv::gfx::vk_wire::WireDescriptorBufferInfo{ubuf, 0ULL, 256ULL}));
            // Write 2: texel buffer view
            VK_CHECK(w.write_pod<uint64_t>(ds0));
            VK_CHECK(w.write_pod<uint32_t>(2u));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_pod<uint32_t>(VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER));
            VK_CHECK(w.write_pod<uint32_t>(2u));
            VK_CHECK(w.write_pod<uint64_t>(bview));
            if (has_iub) {
                const std::array<uint32_t, 4> iub_data = {1u, 2u, 3u, 4u};
                VK_CHECK(w.write_pod<uint64_t>(ds0));
                VK_CHECK(w.write_pod<uint32_t>(3u));
                VK_CHECK(w.write_pod<uint32_t>(0u));
                VK_CHECK(w.write_pod<uint32_t>(16u));
                VK_CHECK(w.write_pod<uint32_t>(VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK));
                VK_CHECK(w.write_pod<uint32_t>(3u));
                VK_CHECK(w.write_bytes(iub_data.data(), sizeof(iub_data)));
            }
            // 1 copy: ds0 binding 1 -> ds1 binding 1
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_pod<uint64_t>(ds0));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint64_t>(ds1));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            send_ok(w.finish_packet(QIV_VK_OP_vkUpdateDescriptorSets, seq++));
        }

        // Create DescriptorUpdateTemplate and update ds1 via template
        uint64_t dut_id = 0ULL;
        {
            std::vector<qiv::gfx::vk_wire::WireDescriptorUpdateTemplateEntry> ents = {
                {0u, 0u, 1u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 0u, 24u},
                {1u, 0u, 1u, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 24u, 24u},
                {2u, 0u, 1u, VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, 48u, 8u},
            };
            if (has_iub) {
                ents.push_back({3u, 0u, 16u, VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK, 56u, 1u});
            }
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_DESCRIPTOR_SET));
            VK_CHECK(w.write_pod<uint64_t>(dsl_id));
            VK_CHECK(w.write_pod<uint32_t>(VK_PIPELINE_BIND_POINT_GRAPHICS));
            VK_CHECK(w.write_pod<uint64_t>(pl_id));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_array<qiv::gfx::vk_wire::WireDescriptorUpdateTemplateEntry>(ents));
            send_ok(w.finish_packet(QIV_VK_OP_vkCreateDescriptorUpdateTemplate, seq++));
            VK_CHECK(rr->read_pod(dut_id));
        }
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint64_t>(ds1));
            VK_CHECK(w.write_pod<uint64_t>(dut_id));
            VK_CHECK(w.write_pod(qiv::gfx::vk_wire::WireDescriptorImageInfo{
                samp_id, tex_iv, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0u}));
            VK_CHECK(w.write_pod(qiv::gfx::vk_wire::WireDescriptorBufferInfo{ubuf, 0ULL, 256ULL}));
            VK_CHECK(w.write_pod<uint64_t>(bview));
            if (has_iub) {
                const std::array<uint32_t, 4> iub_data = {5u, 6u, 7u, 8u};
                VK_CHECK(w.write_bytes(iub_data.data(), sizeof(iub_data)));
            }
            send_ok(w.finish_packet(QIV_VK_OP_vkUpdateDescriptorSetWithTemplate, seq++));
        }
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint64_t>(dp_id));
            VK_CHECK(w.write_array<uint64_t>(std::array<uint64_t, 1>{ds1}));
            send_ok(w.finish_packet(QIV_VK_OP_vkFreeDescriptorSets, seq++));
        }
        {
            // Separate descriptor pool to exercise vkResetDescriptorPool
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            const std::array<qiv::gfx::vk_wire::WireDescriptorPoolSize, 1> ps = {{
                {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1u},
            }};
            VK_CHECK(w.write_array<qiv::gfx::vk_wire::WireDescriptorPoolSize>(ps));
            send_ok(w.finish_packet(QIV_VK_OP_vkCreateDescriptorPool, seq++));
            uint64_t dp2 = 0ULL;
            VK_CHECK(rr->read_pod(dp2));
            qiv::gfx::VkWireWriter rw;
            VK_CHECK(rw.write_pod<uint64_t>(dp2));
            VK_CHECK(rw.write_pod<uint32_t>(0u));
            send_ok(rw.finish_packet(QIV_VK_OP_vkResetDescriptorPool, seq++));
            destroy_h(QIV_VK_OP_vkDestroyDescriptorPool, dp2);
        }

        // Shader modules (vertex + fragment)
        auto mk_shader = [&](const std::vector<uint32_t>& spv) -> uint64_t {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_bytes(spv.data(), spv.size() * sizeof(uint32_t)));
            send_ok(w.finish_packet(QIV_VK_OP_vkCreateShaderModule, seq++));
            uint64_t id = 0ULL;
            VK_CHECK(rr->read_pod(id));
            return id;
        };
        const uint64_t vs_id = mk_shader(make_quad_vert_spirv());
        const uint64_t fs_id = mk_shader(make_quad_frag_spirv());

        // RenderPass v1 (2 attachments, 2 subpasses, 1 dependency)
        uint64_t rp1_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(0u));
            const std::array<qiv::gfx::vk_wire::WireAttachmentDescription, 2> atts = {{
                {0u, VK_FORMAT_R8G8B8A8_UNORM, VK_SAMPLE_COUNT_1_BIT,
                 VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE,
                 VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE,
                 VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL},
                {0u, VK_FORMAT_D32_SFLOAT_S8_UINT, VK_SAMPLE_COUNT_1_BIT,
                 VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_DONT_CARE,
                 VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_DONT_CARE,
                 VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL},
            }};
            VK_CHECK(w.write_array<qiv::gfx::vk_wire::WireAttachmentDescription>(atts));
            VK_CHECK(w.write_pod<uint32_t>(2u)); // 2 subpasses
            const std::array<qiv::gfx::vk_wire::WireAttachmentRef, 1> col_ref = {{
                {0u, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL},
            }};
            const qiv::gfx::vk_wire::WireAttachmentRef ds_ref{1u, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
            for (uint32_t sp = 0u; sp < 2u; ++sp) {
                VK_CHECK(w.write_pod<uint32_t>(0u));
                VK_CHECK(w.write_pod<uint32_t>(VK_PIPELINE_BIND_POINT_GRAPHICS));
                VK_CHECK(w.write_pod<uint64_t>(0ULL)); // inputs
                VK_CHECK(w.write_array<qiv::gfx::vk_wire::WireAttachmentRef>(col_ref));
                VK_CHECK(w.write_pod<uint64_t>(0ULL)); // resolves
                VK_CHECK(w.write_pod<uint32_t>(1u));   // has_ds
                VK_CHECK(w.write_pod(ds_ref));
                VK_CHECK(w.write_pod<uint64_t>(0ULL)); // preserve
            }
            const std::array<qiv::gfx::vk_wire::WireSubpassDependency, 1> deps = {{
                {0u, 1u,
                 VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                 VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                 VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                 VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                 VK_DEPENDENCY_BY_REGION_BIT},
            }};
            VK_CHECK(w.write_array<qiv::gfx::vk_wire::WireSubpassDependency>(deps));
            send_ok(w.finish_packet(QIV_VK_OP_vkCreateRenderPass, seq++));
            VK_CHECK(rr->read_pod(rp1_id));
        }

        // RenderPass v2 (2 attachments, 2 subpasses, 1 dependency)
        uint64_t rp2_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(0u));
            const std::array<qiv::gfx::vk_wire::WireAttachmentDescription2, 2> atts = {{
                {0u, VK_FORMAT_R8G8B8A8_UNORM, VK_SAMPLE_COUNT_1_BIT,
                 VK_ATTACHMENT_LOAD_OP_LOAD, VK_ATTACHMENT_STORE_OP_STORE,
                 VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE,
                 VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                 0u, 0u, 0u},
                {0u, VK_FORMAT_D32_SFLOAT_S8_UINT, VK_SAMPLE_COUNT_1_BIT,
                 VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_DONT_CARE,
                 VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_DONT_CARE,
                 VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                 0u, 0u, 0u},
            }};
            VK_CHECK(w.write_array<qiv::gfx::vk_wire::WireAttachmentDescription2>(atts));
            VK_CHECK(w.write_pod<uint32_t>(2u));
            const std::array<qiv::gfx::vk_wire::WireAttachmentRef2, 1> col_ref = {{
                {0u, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, 0u, 0u, 0u},
            }};
            const qiv::gfx::vk_wire::WireAttachmentRef2 ds_ref{
                1u, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, 0u, 0u, 0u};
            for (uint32_t sp = 0u; sp < 2u; ++sp) {
                VK_CHECK(w.write_pod<uint32_t>(0u));
                VK_CHECK(w.write_pod<uint32_t>(VK_PIPELINE_BIND_POINT_GRAPHICS));
                VK_CHECK(w.write_pod<uint32_t>(0u));
                VK_CHECK(w.write_pod<uint64_t>(0ULL));
                VK_CHECK(w.write_array<qiv::gfx::vk_wire::WireAttachmentRef2>(col_ref));
                VK_CHECK(w.write_pod<uint64_t>(0ULL));
                VK_CHECK(w.write_pod<uint32_t>(1u));
                VK_CHECK(w.write_pod(ds_ref));
                VK_CHECK(w.write_pod<uint32_t>(0u));
                VK_CHECK(w.write_pod<uint32_t>(0u));
                VK_CHECK(w.write_pod<uint32_t>(0u));
                VK_CHECK(w.write_pod(qiv::gfx::vk_wire::WireAttachmentRef2{}));
                VK_CHECK(w.write_pod<uint64_t>(0ULL));
            }
            const std::array<qiv::gfx::vk_wire::WireSubpassDependency2, 1> deps = {{
                {0u, 1u,
                 VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                 VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                 VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                 VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                 VK_DEPENDENCY_BY_REGION_BIT, 0},
            }};
            VK_CHECK(w.write_array<qiv::gfx::vk_wire::WireSubpassDependency2>(deps));
            VK_CHECK(w.write_pod<uint64_t>(0ULL)); // correlatedViewMasks
            send_ok(w.finish_packet(QIV_VK_OP_vkCreateRenderPass2, seq++));
            VK_CHECK(rr->read_pod(rp2_id));
        }

        // Standard framebuffers for rp1 and rp2, plus imageless framebuffer if supported
        auto mk_fb = [&](uint64_t rp_id) -> uint64_t {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint64_t>(rp_id));
            VK_CHECK(w.write_pod<uint32_t>(kDim));
            VK_CHECK(w.write_pod<uint32_t>(kDim));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_array<uint64_t>(std::array<uint64_t, 2>{col_iv, ds_iv}));
            send_ok(w.finish_packet(QIV_VK_OP_vkCreateFramebuffer, seq++));
            uint64_t id = 0ULL;
            VK_CHECK(rr->read_pod(id));
            return id;
        };
        const uint64_t fb1_id = mk_fb(rp1_id);
        const uint64_t fb2_id = mk_fb(rp2_id);
        uint64_t fb_imageless_id = 0ULL;
        if (svc.imageless_framebuffer_enabled) {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(VK_FRAMEBUFFER_CREATE_IMAGELESS_BIT));
            VK_CHECK(w.write_pod<uint64_t>(rp1_id));
            VK_CHECK(w.write_pod<uint32_t>(kDim));
            VK_CHECK(w.write_pod<uint32_t>(kDim));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_pod<uint64_t>(0ULL)); // empty view_ids
            VK_CHECK(w.write_pod<uint32_t>(2u));   // 2 attachment infos
            // color att
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT));
            VK_CHECK(w.write_pod<uint32_t>(kDim));
            VK_CHECK(w.write_pod<uint32_t>(kDim));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_array<uint32_t>(std::array<uint32_t, 1>{VK_FORMAT_R8G8B8A8_UNORM}));
            // depth/stencil att
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT));
            VK_CHECK(w.write_pod<uint32_t>(kDim));
            VK_CHECK(w.write_pod<uint32_t>(kDim));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_array<uint32_t>(std::array<uint32_t, 1>{VK_FORMAT_D32_SFLOAT_S8_UINT}));
            send_ok(w.finish_packet(QIV_VK_OP_vkCreateFramebuffer, seq++));
            VK_CHECK(rr->read_pod(fb_imageless_id));
        }

        // Batch-create 2 Graphics Pipelines (pipe1: classic dynamic states on rp1; pipe2: EDS 1/2 on rp2)
        uint64_t pipe1_id = 0ULL;
        uint64_t pipe2_id = 0ULL;
        {
            auto write_gfx_pipe = [&](qiv::gfx::VkWireWriter& w, uint64_t rp_id, bool use_eds) {
                VK_CHECK(w.write_pod<uint32_t>(0u)); // flags
                VK_CHECK(w.write_pod<uint32_t>(2u)); // 2 stages
                // Vertex stage
                VK_CHECK(w.write_pod<uint32_t>(0u));
                VK_CHECK(w.write_pod<uint32_t>(VK_SHADER_STAGE_VERTEX_BIT));
                VK_CHECK(w.write_pod<uint64_t>(vs_id));
                VK_CHECK(w.write_string("main"));
                VK_CHECK(w.write_pod<uint32_t>(0u)); // no spec
                // Fragment stage
                VK_CHECK(w.write_pod<uint32_t>(0u));
                VK_CHECK(w.write_pod<uint32_t>(VK_SHADER_STAGE_FRAGMENT_BIT));
                VK_CHECK(w.write_pod<uint64_t>(fs_id));
                VK_CHECK(w.write_string("main"));
                VK_CHECK(w.write_pod<uint32_t>(0u)); // no spec
                // Vertex input
                VK_CHECK(w.write_pod<uint8_t>(1u));
                VK_CHECK(w.write_pod<uint32_t>(0u));
                const std::array<qiv::gfx::vk_wire::WireVertexInputBinding, 1> vbs = {{
                    {0u, static_cast<uint32_t>(sizeof(VertexPosUv)), VK_VERTEX_INPUT_RATE_VERTEX},
                }};
                const std::array<qiv::gfx::vk_wire::WireVertexInputAttribute, 2> vas = {{
                    {0u, 0u, VK_FORMAT_R32G32B32_SFLOAT, 0u},
                    {1u, 0u, VK_FORMAT_R32G32_SFLOAT, 12u},
                }};
                VK_CHECK(w.write_array<qiv::gfx::vk_wire::WireVertexInputBinding>(vbs));
                VK_CHECK(w.write_array<qiv::gfx::vk_wire::WireVertexInputAttribute>(vas));
                // Input assembly
                VK_CHECK(w.write_pod<uint8_t>(1u));
                VK_CHECK(w.write_pod<uint32_t>(0u));
                VK_CHECK(w.write_pod<uint32_t>(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST));
                VK_CHECK(w.write_pod<uint32_t>(0u));
                // Tessellation: none
                VK_CHECK(w.write_pod<uint8_t>(0u));
                // Viewport state
                VK_CHECK(w.write_pod<uint8_t>(1u));
                VK_CHECK(w.write_pod<uint32_t>(0u));
                VK_CHECK(w.write_pod<uint32_t>(use_eds ? 0u : 1u));
                VK_CHECK(w.write_pod<uint64_t>(0ULL));
                VK_CHECK(w.write_pod<uint32_t>(use_eds ? 0u : 1u));
                VK_CHECK(w.write_pod<uint64_t>(0ULL));
                // Rasterization state
                VK_CHECK(w.write_pod<uint8_t>(1u));
                VK_CHECK(w.write_pod<uint32_t>(0u));
                VK_CHECK(w.write_pod<uint32_t>(0u)); // depthClamp
                VK_CHECK(w.write_pod<uint32_t>(0u)); // discard
                VK_CHECK(w.write_pod<uint32_t>(VK_POLYGON_MODE_FILL));
                VK_CHECK(w.write_pod<uint32_t>(VK_CULL_MODE_NONE));
                VK_CHECK(w.write_pod<uint32_t>(VK_FRONT_FACE_COUNTER_CLOCKWISE));
                VK_CHECK(w.write_pod<uint32_t>(0u)); // depthBiasEnable
                VK_CHECK(w.write_pod<float>(0.0f));
                VK_CHECK(w.write_pod<float>(0.0f));
                VK_CHECK(w.write_pod<float>(0.0f));
                VK_CHECK(w.write_pod<float>(1.0f));
                // Multisample state
                VK_CHECK(w.write_pod<uint8_t>(1u));
                VK_CHECK(w.write_pod<uint32_t>(0u));
                VK_CHECK(w.write_pod<uint32_t>(VK_SAMPLE_COUNT_1_BIT));
                VK_CHECK(w.write_pod<uint32_t>(0u));
                VK_CHECK(w.write_pod<float>(1.0f));
                VK_CHECK(w.write_pod<uint32_t>(0u));
                VK_CHECK(w.write_pod<uint32_t>(0u));
                VK_CHECK(w.write_pod<uint64_t>(0ULL));
                // Depth-stencil state
                VK_CHECK(w.write_pod<uint8_t>(1u));
                VK_CHECK(w.write_pod<uint32_t>(0u));
                VK_CHECK(w.write_pod<uint32_t>(1u)); // depthTest
                VK_CHECK(w.write_pod<uint32_t>(1u)); // depthWrite
                VK_CHECK(w.write_pod<uint32_t>(VK_COMPARE_OP_LESS_OR_EQUAL));
                VK_CHECK(w.write_pod<uint32_t>(0u)); // depthBounds
                VK_CHECK(w.write_pod<uint32_t>(0u)); // stencil
                const qiv::gfx::vk_wire::WireStencilOpState st_noop{
                    VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_COMPARE_OP_ALWAYS, 0xFFu, 0xFFu, 0u};
                VK_CHECK(w.write_pod(st_noop));
                VK_CHECK(w.write_pod(st_noop));
                VK_CHECK(w.write_pod<float>(0.0f));
                VK_CHECK(w.write_pod<float>(1.0f));
                // Color blend state
                VK_CHECK(w.write_pod<uint8_t>(1u));
                VK_CHECK(w.write_pod<uint32_t>(0u));
                VK_CHECK(w.write_pod<uint32_t>(0u));
                VK_CHECK(w.write_pod<uint32_t>(VK_LOGIC_OP_COPY));
                VK_CHECK(w.write_pod(std::array<float, 4>{0.0f, 0.0f, 0.0f, 0.0f}));
                const std::array<qiv::gfx::vk_wire::WireColorBlendAttachment, 1> cba = {{
                    {0u, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, VK_BLEND_OP_ADD,
                     VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, VK_BLEND_OP_ADD, 0xFu},
                }};
                VK_CHECK(w.write_array<qiv::gfx::vk_wire::WireColorBlendAttachment>(cba));
                // Dynamic states
                VK_CHECK(w.write_pod<uint8_t>(1u));
                VK_CHECK(w.write_pod<uint32_t>(0u));
                std::vector<uint32_t> dyn;
                if (!use_eds) {
                    dyn = {
                        VK_DYNAMIC_STATE_VIEWPORT,
                        VK_DYNAMIC_STATE_SCISSOR,
                        VK_DYNAMIC_STATE_LINE_WIDTH,
                        VK_DYNAMIC_STATE_DEPTH_BIAS,
                        VK_DYNAMIC_STATE_BLEND_CONSTANTS,
                        VK_DYNAMIC_STATE_DEPTH_BOUNDS,
                        VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK,
                        VK_DYNAMIC_STATE_STENCIL_WRITE_MASK,
                        VK_DYNAMIC_STATE_STENCIL_REFERENCE,
                    };
                } else {
                    dyn = {
                        VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT,
                        VK_DYNAMIC_STATE_SCISSOR_WITH_COUNT,
                        VK_DYNAMIC_STATE_CULL_MODE,
                        VK_DYNAMIC_STATE_FRONT_FACE,
                        VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY,
                        VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE,
                        VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE,
                        VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE,
                        VK_DYNAMIC_STATE_DEPTH_COMPARE_OP,
                        VK_DYNAMIC_STATE_DEPTH_BOUNDS_TEST_ENABLE,
                        VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE,
                        VK_DYNAMIC_STATE_STENCIL_OP,
                        VK_DYNAMIC_STATE_RASTERIZER_DISCARD_ENABLE,
                        VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE,
                        VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE,
                    };
                }
                VK_CHECK(w.write_array<uint32_t>(dyn));
                VK_CHECK(w.write_pod<uint64_t>(pl_id));
                VK_CHECK(w.write_pod<uint64_t>(rp_id));
                VK_CHECK(w.write_pod<uint32_t>(0u));   // subpass
                VK_CHECK(w.write_pod<uint64_t>(0ULL)); // basePipelineHandle
                VK_CHECK(w.write_pod<int32_t>(-1));    // basePipelineIndex
                VK_CHECK(w.write_pod<uint8_t>(0u));    // no VkPipelineRenderingCreateInfo
            };

            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint64_t>(0ULL));
            VK_CHECK(w.write_pod<uint32_t>(2u));
            write_gfx_pipe(w, rp1_id, false);
            write_gfx_pipe(w, rp2_id, true);
            send_ok(w.finish_packet(QIV_VK_OP_vkCreateGraphicsPipelines, seq++));
            auto ids = rr->read_array<uint64_t>(4u);
            VK_CHECK(ids.has_value() && ids->size() == 2u);
            pipe1_id = (*ids)[0];
            pipe2_id = (*ids)[1];
        }

        // Command pool + primary CB + secondary CB + fence
        uint64_t cp_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            send_ok(w.finish_packet(QIV_VK_OP_vkCreateCommandPool, seq++));
            VK_CHECK(rr->read_pod(cp_id));
        }
        uint64_t pri_cb = 0ULL;
        uint64_t sec_cb = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint64_t>(cp_id));
            VK_CHECK(w.write_pod<uint32_t>(VK_COMMAND_BUFFER_LEVEL_PRIMARY));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            send_ok(w.finish_packet(QIV_VK_OP_vkAllocateCommandBuffers, seq++));
            auto ids = rr->read_array<uint64_t>(4u);
            VK_CHECK(ids.has_value() && ids->size() == 1u);
            pri_cb = (*ids)[0];
        }
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint64_t>(cp_id));
            VK_CHECK(w.write_pod<uint32_t>(VK_COMMAND_BUFFER_LEVEL_SECONDARY));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            send_ok(w.finish_packet(QIV_VK_OP_vkAllocateCommandBuffers, seq++));
            auto ids = rr->read_array<uint64_t>(4u);
            VK_CHECK(ids.has_value() && ids->size() == 1u);
            sec_cb = (*ids)[0];
        }
        uint64_t fence_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(0u));
            send_ok(w.finish_packet(QIV_VK_OP_vkCreateFence, seq++));
            VK_CHECK(rr->read_pod(fence_id));
        }

        // Record secondary CB (render pass continue in rp1 subpass 1)
        {
            VkCommandBufferInheritanceInfo inh{};
            inh.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO;
            inh.renderPass = reinterpret_cast<VkRenderPass>(static_cast<uintptr_t>(rp1_id));
            inh.subpass = 1u;
            inh.framebuffer = reinterpret_cast<VkFramebuffer>(static_cast<uintptr_t>(fb1_id));
            qiv::vk::QivVkCmdRecorder srec;
            VK_CHECK(srec.begin(
                VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT | VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
                &inh));
            VkClearAttachment ca{};
            ca.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            ca.colorAttachment = 0u;
            ca.clearValue.color.float32[0] = 0.2f;
            ca.clearValue.color.float32[3] = 1.0f;
            VkClearRect cr{{{0, 0}, {kDim, kDim}}, 0u, 1u};
            srec.cmd_clear_attachments(1u, &ca, 1u, &cr);
            VK_CHECK(srec.end());
            send_ok(srec.build_blob_packet(sec_cb, seq++));
        }

        // Record primary CB exercising RP1 (draws + classic dynamic states + sec CB) & RP2 (EDS 1/2)
        {
            auto resolve_id = [](VkCommandBuffer h) noexcept -> uint64_t {
                return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(h));
            };
            qiv::vk::QivVkCmdRecorder rec(resolve_id);
            VK_CHECK(rec.begin(VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr));

            // Transition tex_img to SHADER_READ_ONLY_OPTIMAL
            VkImageMemoryBarrier tex_bar{};
            tex_bar.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            tex_bar.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            tex_bar.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            tex_bar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            tex_bar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            tex_bar.image = reinterpret_cast<VkImage>(static_cast<uintptr_t>(tex_img));
            tex_bar.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
            tex_bar.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            rec.cmd_pipeline_barrier(
                VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                0u, 0u, nullptr, 0u, nullptr, 1u, &tex_bar);

            // RenderPass 1: classic dynamic states + push constants + draw + drawIndexed + secondary CB
            VkClearValue clears[2]{};
            clears[0].color.float32[0] = 0.1f;
            clears[0].color.float32[3] = 1.0f;
            clears[1].depthStencil = {1.0f, 0u};
            VkRenderPassBeginInfo rpbi{};
            rpbi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
            rpbi.renderPass = reinterpret_cast<VkRenderPass>(static_cast<uintptr_t>(rp1_id));
            rpbi.framebuffer = reinterpret_cast<VkFramebuffer>(static_cast<uintptr_t>(fb1_id));
            rpbi.renderArea = {{0, 0}, {kDim, kDim}};
            rpbi.clearValueCount = 2u;
            rpbi.pClearValues = clears;
            rec.cmd_begin_render_pass(&rpbi, VK_SUBPASS_CONTENTS_INLINE);

            rec.cmd_bind_pipeline(VK_PIPELINE_BIND_POINT_GRAPHICS, reinterpret_cast<VkPipeline>(static_cast<uintptr_t>(pipe1_id)));
            const VkDescriptorSet dset0 = reinterpret_cast<VkDescriptorSet>(static_cast<uintptr_t>(ds0));
            rec.cmd_bind_descriptor_sets(
                VK_PIPELINE_BIND_POINT_GRAPHICS,
                reinterpret_cast<VkPipelineLayout>(static_cast<uintptr_t>(pl_id)),
                0u, 1u, &dset0, 0u, nullptr);
            const std::array<float, 4> pc_vals = {1.0f, 0.5f, 0.25f, 1.0f};
            rec.cmd_push_constants(
                reinterpret_cast<VkPipelineLayout>(static_cast<uintptr_t>(pl_id)),
                VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0u, 16u, pc_vals.data());
            const VkBuffer vb_h = reinterpret_cast<VkBuffer>(static_cast<uintptr_t>(vbuf));
            const VkDeviceSize vb_off = 0ULL;
            rec.cmd_bind_vertex_buffers(0u, 1u, &vb_h, &vb_off);
            rec.cmd_bind_index_buffer(reinterpret_cast<VkBuffer>(static_cast<uintptr_t>(ibuf)), 0ULL, VK_INDEX_TYPE_UINT16);

            const VkViewport vp{0.0f, 0.0f, static_cast<float>(kDim), static_cast<float>(kDim), 0.0f, 1.0f};
            const VkRect2D sc{{0, 0}, {kDim, kDim}};
            const float blend_c[4] = {0.0f, 0.0f, 0.0f, 1.0f};
            rec.cmd_set_viewport(0u, 1u, &vp);
            rec.cmd_set_scissor(0u, 1u, &sc);
            rec.cmd_set_line_width(1.0f);
            rec.cmd_set_depth_bias(0.0f, 0.0f, 0.0f);
            rec.cmd_set_blend_constants(blend_c);
            rec.cmd_set_depth_bounds(0.0f, 1.0f);
            rec.cmd_set_stencil_compare_mask(VK_STENCIL_FACE_FRONT_AND_BACK, 0xFFu);
            rec.cmd_set_stencil_write_mask(VK_STENCIL_FACE_FRONT_AND_BACK, 0xFFu);
            rec.cmd_set_stencil_reference(VK_STENCIL_FACE_FRONT_AND_BACK, 0u);

            VkClearAttachment ca{};
            ca.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            ca.colorAttachment = 0u;
            ca.clearValue.color.float32[1] = 0.5f;
            ca.clearValue.color.float32[3] = 1.0f;
            VkClearRect cr{{{0, 0}, {kDim, kDim}}, 0u, 1u};
            rec.cmd_clear_attachments(1u, &ca, 1u, &cr);
            rec.cmd_draw(3u, 1u, 0u, 0u);
            rec.cmd_draw_indexed(3u, 1u, 0u, 0, 0u);

            rec.cmd_next_subpass(VK_SUBPASS_CONTENTS_SECONDARY_COMMAND_BUFFERS);
            const VkCommandBuffer sec_h = reinterpret_cast<VkCommandBuffer>(static_cast<uintptr_t>(sec_cb));
            rec.cmd_execute_commands(1u, &sec_h);
            rec.cmd_end_render_pass();

            // RenderPass 2: BeginRenderPass2 / NextSubpass2 / EndRenderPass2 + all EDS 1/2 dynamic states
            VkRenderPassBeginInfo rpbi2 = rpbi;
            rpbi2.renderPass = reinterpret_cast<VkRenderPass>(static_cast<uintptr_t>(rp2_id));
            rpbi2.framebuffer = reinterpret_cast<VkFramebuffer>(static_cast<uintptr_t>(fb2_id));
            VkSubpassBeginInfo sbi{VK_STRUCTURE_TYPE_SUBPASS_BEGIN_INFO, nullptr, VK_SUBPASS_CONTENTS_INLINE};
            VkSubpassEndInfo sei{VK_STRUCTURE_TYPE_SUBPASS_END_INFO, nullptr};
            rec.cmd_begin_render_pass2(&rpbi2, &sbi);
            rec.cmd_bind_pipeline(VK_PIPELINE_BIND_POINT_GRAPHICS, reinterpret_cast<VkPipeline>(static_cast<uintptr_t>(pipe2_id)));
            rec.cmd_bind_descriptor_sets(
                VK_PIPELINE_BIND_POINT_GRAPHICS,
                reinterpret_cast<VkPipelineLayout>(static_cast<uintptr_t>(pl_id)),
                0u, 1u, &dset0, 0u, nullptr);
            const VkDeviceSize vb_sz = sizeof(verts);
            const VkDeviceSize vb_stride = sizeof(VertexPosUv);
            rec.cmd_bind_vertex_buffers2(0u, 1u, &vb_h, &vb_off, &vb_sz, &vb_stride);
            rec.cmd_set_viewport_with_count(1u, &vp);
            rec.cmd_set_scissor_with_count(1u, &sc);
            rec.cmd_set_cull_mode(VK_CULL_MODE_NONE);
            rec.cmd_set_front_face(VK_FRONT_FACE_COUNTER_CLOCKWISE);
            rec.cmd_set_primitive_topology(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
            rec.cmd_set_depth_test_enable(VK_TRUE);
            rec.cmd_set_depth_write_enable(VK_TRUE);
            rec.cmd_set_depth_compare_op(VK_COMPARE_OP_LESS_OR_EQUAL);
            rec.cmd_set_depth_bounds_test_enable(VK_FALSE);
            rec.cmd_set_stencil_test_enable(VK_FALSE);
            rec.cmd_set_stencil_op(
                VK_STENCIL_FACE_FRONT_AND_BACK,
                VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_COMPARE_OP_ALWAYS);
            rec.cmd_set_rasterizer_discard_enable(VK_FALSE);
            rec.cmd_set_depth_bias_enable(VK_FALSE);
            rec.cmd_set_primitive_restart_enable(VK_FALSE);
            rec.cmd_draw(3u, 1u, 0u, 0u);
            rec.cmd_next_subpass2(&sbi, &sei);
            rec.cmd_end_render_pass2(&sei);

            VK_CHECK(rec.end());
            send_ok(rec.build_blob_packet(pri_cb, seq++));
        }

        // Submit + Wait + ResetCB + ResetCommandPool
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_pod<uint64_t>(fence_id));
            VK_CHECK(w.write_pod<uint64_t>(0ULL));
            VK_CHECK(w.write_pod<uint64_t>(0ULL));
            VK_CHECK(w.write_array<uint64_t>(std::array<uint64_t, 1>{pri_cb}));
            VK_CHECK(w.write_pod<uint64_t>(0ULL));
            VK_CHECK(w.write_pod<uint8_t>(0u));
            send_ok(w.finish_packet(QIV_VK_OP_vkQueueSubmit, seq++));
        }
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_array<uint64_t>(std::array<uint64_t, 1>{fence_id}));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_pod<uint64_t>(5000ULL * 1000ULL * 1000ULL));
            send_ok(w.finish_packet(QIV_VK_OP_vkWaitForFences, seq++));
        }
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint64_t>(pri_cb));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            send_ok(w.finish_packet(QIV_VK_OP_vkResetCommandBuffer, seq++));
        }
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint64_t>(cp_id));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            send_ok(w.finish_packet(QIV_VK_OP_vkResetCommandPool, seq++));
        }

        // Explicit clean destruction of every object type
        destroy_h(QIV_VK_OP_vkDestroyFence, fence_id);
        destroy_h(QIV_VK_OP_vkDestroyCommandPool, cp_id);
        destroy_h(QIV_VK_OP_vkDestroyPipeline, pipe1_id);
        destroy_h(QIV_VK_OP_vkDestroyPipeline, pipe2_id);
        if (fb_imageless_id != 0ULL) {
            destroy_h(QIV_VK_OP_vkDestroyFramebuffer, fb_imageless_id);
        }
        destroy_h(QIV_VK_OP_vkDestroyFramebuffer, fb2_id);
        destroy_h(QIV_VK_OP_vkDestroyFramebuffer, fb1_id);
        destroy_h(QIV_VK_OP_vkDestroyRenderPass, rp2_id);
        destroy_h(QIV_VK_OP_vkDestroyRenderPass, rp1_id);
        destroy_h(QIV_VK_OP_vkDestroyShaderModule, fs_id);
        destroy_h(QIV_VK_OP_vkDestroyShaderModule, vs_id);
        destroy_h(QIV_VK_OP_vkDestroyDescriptorUpdateTemplate, dut_id);
        destroy_h(QIV_VK_OP_vkDestroyDescriptorPool, dp_id);
        destroy_h(QIV_VK_OP_vkDestroyPipelineLayout, pl_id);
        destroy_h(QIV_VK_OP_vkDestroyDescriptorSetLayout, dsl_id);
        destroy_h(QIV_VK_OP_vkDestroySampler, samp_id);
        destroy_h(QIV_VK_OP_vkDestroyBufferView, bview);
        destroy_h(QIV_VK_OP_vkDestroyImageView, ds_iv);
        destroy_h(QIV_VK_OP_vkDestroyImageView, col_iv);
        destroy_h(QIV_VK_OP_vkDestroyImageView, tex_iv);
        destroy_h(QIV_VK_OP_vkDestroyImage, ds_img);
        destroy_h(QIV_VK_OP_vkDestroyImage, col_img);
        destroy_h(QIV_VK_OP_vkDestroyImage, tex_img);
        destroy_h(QIV_VK_OP_vkFreeMemory, ds_mem);
        destroy_h(QIV_VK_OP_vkFreeMemory, col_mem);
        destroy_h(QIV_VK_OP_vkFreeMemory, tex_mem);
        destroy_h(QIV_VK_OP_vkDestroyBuffer, tbuf);
        destroy_h(QIV_VK_OP_vkDestroyBuffer, ubuf);
        destroy_h(QIV_VK_OP_vkDestroyBuffer, ibuf);
        destroy_h(QIV_VK_OP_vkDestroyBuffer, vbuf);
        destroy_h(QIV_VK_OP_vkFreeMemory, bmem);
        gdec.destroy_all();
    }

    // -------------------------------------------------------------------------
    // 6. S6.3 BindMemory2, Transfers, Clears, Copies, Blits & MSAA Resolve (v1 & v2)
    // -------------------------------------------------------------------------
    {
        ScopedSeedDump seed_dump("seed_lavapipe_transfers_blits.bin");
        qiv::gfx::VulkanWireDecoder tdec(svc);
        std::vector<uint8_t> rep;
        std::optional<qiv::gfx::VkWireReader> rr;
        uint64_t seq = 1ULL;

        auto send_ok = [&](const std::vector<uint8_t>& pkt) {
            VK_CHECK(dispatch_and_open(tdec, pkt, rep, rr).vk_result == VK_SUCCESS);
        };
        auto mk_buf = [&](uint64_t bytes, uint32_t usage) -> uint64_t {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(usage));
            VK_CHECK(w.write_pod<uint64_t>(bytes));
            VK_CHECK(w.write_pod<uint32_t>(VK_SHARING_MODE_EXCLUSIVE));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            send_ok(w.finish_packet(QIV_VK_OP_vkCreateBuffer, seq++));
            uint64_t id = 0ULL;
            VK_CHECK(rr->read_pod(id));
            return id;
        };
        auto mk_mem = [&](uint64_t bytes, uint32_t mtype) -> uint64_t {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint64_t>(bytes));
            VK_CHECK(w.write_pod<uint32_t>(mtype));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint64_t>(0ULL));
            send_ok(w.finish_packet(QIV_VK_OP_vkAllocateMemory, seq++));
            uint64_t id = 0ULL;
            VK_CHECK(rr->read_pod(id));
            return id;
        };
        auto mk_img = [&](uint32_t fmt, uint32_t w_px, uint32_t h_px, uint32_t samples, uint32_t usage) -> uint64_t {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(VK_IMAGE_TYPE_2D));
            VK_CHECK(w.write_pod<uint32_t>(fmt));
            VK_CHECK(w.write_pod<uint32_t>(w_px));
            VK_CHECK(w.write_pod<uint32_t>(h_px));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_pod<uint32_t>(samples));
            VK_CHECK(w.write_pod<uint32_t>(VK_IMAGE_TILING_OPTIMAL));
            VK_CHECK(w.write_pod<uint32_t>(usage));
            VK_CHECK(w.write_pod<uint32_t>(VK_SHARING_MODE_EXCLUSIVE));
            VK_CHECK(w.write_pod<uint32_t>(VK_IMAGE_LAYOUT_UNDEFINED));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            send_ok(w.finish_packet(QIV_VK_OP_vkCreateImage, seq++));
            uint64_t id = 0ULL;
            VK_CHECK(rr->read_pod(id));
            return id;
        };
        auto img_req = [&](uint64_t img_id) -> uint64_t {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint64_t>(img_id));
            send_ok(w.finish_packet(QIV_VK_OP_vkGetImageMemoryRequirements, seq++));
            uint64_t sz = 0ULL;
            VK_CHECK(rr->read_pod(sz));
            return sz;
        };

        // Handshake
        {
            qiv::gfx::VkWireWriter w;
            const QivVkHandshakeRequest hs{};
            VK_CHECK(w.write_pod(hs));
            send_ok(w.finish_packet(QIV_VK_OP_QIV_QUERY_HOST_CAPS, seq++));
        }

        constexpr uint32_t kDim = 16u;
        const uint64_t b_src = mk_buf(4096ULL, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT);
        const uint64_t b_dst = mk_buf(4096ULL, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT);
        const uint64_t bmem = mk_mem(65536ULL, 1u);
        {
            const std::array<qiv::gfx::vk_wire::WireBindMemoryEntry, 2> binds = {{
                {b_src, bmem, 0ULL},
                {b_dst, bmem, 8192ULL},
            }};
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_array<qiv::gfx::vk_wire::WireBindMemoryEntry>(binds));
            send_ok(w.finish_packet(QIV_VK_OP_vkBindBufferMemory2, seq++));
        }

        const uint64_t img_a = mk_img(
            VK_FORMAT_R8G8B8A8_UNORM, kDim, kDim, VK_SAMPLE_COUNT_1_BIT,
            VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
        const uint64_t img_b = mk_img(
            VK_FORMAT_R8G8B8A8_UNORM, kDim, kDim, VK_SAMPLE_COUNT_1_BIT,
            VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
        const uint64_t img_msaa = mk_img(
            VK_FORMAT_R8G8B8A8_UNORM, kDim, kDim, VK_SAMPLE_COUNT_4_BIT,
            VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
        const uint64_t img_res = mk_img(
            VK_FORMAT_R8G8B8A8_UNORM, kDim, kDim, VK_SAMPLE_COUNT_1_BIT,
            VK_IMAGE_USAGE_TRANSFER_DST_BIT);
        const uint64_t img_ds = mk_img(
            VK_FORMAT_D32_SFLOAT_S8_UINT, kDim, kDim, VK_SAMPLE_COUNT_1_BIT,
            VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT);

        const uint64_t ma = mk_mem(std::max<uint64_t>(65536ULL, img_req(img_a)), 0u);
        const uint64_t mb = mk_mem(std::max<uint64_t>(65536ULL, img_req(img_b)), 0u);
        const uint64_t mm = mk_mem(std::max<uint64_t>(65536ULL, img_req(img_msaa)), 0u);
        const uint64_t mr = mk_mem(std::max<uint64_t>(65536ULL, img_req(img_res)), 0u);
        const uint64_t md = mk_mem(std::max<uint64_t>(65536ULL, img_req(img_ds)), 0u);
        {
            const std::array<qiv::gfx::vk_wire::WireBindMemoryEntry, 5> ibinds = {{
                {img_a, ma, 0ULL},
                {img_b, mb, 0ULL},
                {img_msaa, mm, 0ULL},
                {img_res, mr, 0ULL},
                {img_ds, md, 0ULL},
            }};
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_array<qiv::gfx::vk_wire::WireBindMemoryEntry>(ibinds));
            send_ok(w.finish_packet(QIV_VK_OP_vkBindImageMemory2, seq++));
        }
        uint64_t msaa_iv = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint64_t>(img_msaa));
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
            send_ok(w.finish_packet(QIV_VK_OP_vkCreateImageView, seq++));
            VK_CHECK(rr->read_pod(msaa_iv));
        }

        uint64_t cp = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            send_ok(w.finish_packet(QIV_VK_OP_vkCreateCommandPool, seq++));
            VK_CHECK(rr->read_pod(cp));
        }
        uint64_t cb = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint64_t>(cp));
            VK_CHECK(w.write_pod<uint32_t>(VK_COMMAND_BUFFER_LEVEL_PRIMARY));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            send_ok(w.finish_packet(QIV_VK_OP_vkAllocateCommandBuffers, seq++));
            auto ids = rr->read_array<uint64_t>(4u);
            VK_CHECK(ids.has_value() && ids->size() == 1u);
            cb = (*ids)[0];
        }
        uint64_t fence = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(0u));
            send_ok(w.finish_packet(QIV_VK_OP_vkCreateFence, seq++));
            VK_CHECK(rr->read_pod(fence));
        }

        qiv::vk::QivVkCmdRecorder rec;
        VK_CHECK(rec.begin(VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr));
        const std::array<uint32_t, 4> upd_data = {0x11223344u, 0x55667788u, 0x99AABBCCu, 0xDDEEFF00u};
        const auto h_bsrc = reinterpret_cast<VkBuffer>(static_cast<uintptr_t>(b_src));
        const auto h_bdst = reinterpret_cast<VkBuffer>(static_cast<uintptr_t>(b_dst));
        const auto h_ia = reinterpret_cast<VkImage>(static_cast<uintptr_t>(img_a));
        const auto h_ib = reinterpret_cast<VkImage>(static_cast<uintptr_t>(img_b));
        const auto h_im = reinterpret_cast<VkImage>(static_cast<uintptr_t>(img_msaa));
        const auto h_ir = reinterpret_cast<VkImage>(static_cast<uintptr_t>(img_res));
        const auto h_id = reinterpret_cast<VkImage>(static_cast<uintptr_t>(img_ds));

        rec.cmd_update_buffer(h_bsrc, 0ULL, sizeof(upd_data), upd_data.data());
        rec.cmd_fill_buffer(h_bsrc, 64ULL, 1024ULL, 0xFF00FF00u);

        VkMemoryBarrier mb1{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT};
        VkBufferMemoryBarrier bb1{};
        bb1.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
        bb1.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        bb1.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        bb1.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bb1.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bb1.buffer = h_bsrc;
        bb1.offset = 0ULL;
        bb1.size = 4096ULL;
        auto mk_ibar = [](VkImage img, VkImageAspectFlags asp, VkImageLayout old_l, VkImageLayout new_l,
                          VkAccessFlags src_a, VkAccessFlags dst_a) {
            VkImageMemoryBarrier b{};
            b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            b.srcAccessMask = src_a;
            b.dstAccessMask = dst_a;
            b.oldLayout = old_l;
            b.newLayout = new_l;
            b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.image = img;
            b.subresourceRange = {asp, 0u, 1u, 0u, 1u};
            return b;
        };
        const std::array<VkImageMemoryBarrier, 5> ibars1 = {{
            mk_ibar(h_ia, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0u, VK_ACCESS_TRANSFER_WRITE_BIT),
            mk_ibar(h_ib, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0u, VK_ACCESS_TRANSFER_WRITE_BIT),
            mk_ibar(h_im, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, 0u, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT),
            mk_ibar(h_ir, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0u, VK_ACCESS_TRANSFER_WRITE_BIT),
            mk_ibar(h_id, VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0u, VK_ACCESS_TRANSFER_WRITE_BIT),
        }};
        rec.cmd_pipeline_barrier(
            VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
            0u, 1u, &mb1, 1u, &bb1, static_cast<uint32_t>(ibars1.size()), ibars1.data());

        // CopyBuffer v1 & v2
        const VkBufferCopy bc{0ULL, 0ULL, 256ULL};
        rec.cmd_copy_buffer(h_bsrc, h_bdst, 1u, &bc);
        const VkBufferCopy2 bc2{VK_STRUCTURE_TYPE_BUFFER_COPY_2, nullptr, 0ULL, 256ULL, 256ULL};
        const VkCopyBufferInfo2 cbi2{VK_STRUCTURE_TYPE_COPY_BUFFER_INFO_2, nullptr, h_bsrc, h_bdst, 1u, &bc2};
        rec.cmd_copy_buffer2(&cbi2);

        // ClearColorImage & ClearDepthStencilImage
        VkClearColorValue cc{};
        cc.float32[0] = 0.5f;
        cc.float32[3] = 1.0f;
        const VkImageSubresourceRange col_rng{VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
        rec.cmd_clear_color_image(h_ia, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cc, 1u, &col_rng);
        const VkClearDepthStencilValue cds{1.0f, 0u};
        const VkImageSubresourceRange ds_rng{VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, 0u, 1u, 0u, 1u};
        rec.cmd_clear_depth_stencil_image(h_id, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cds, 1u, &ds_rng);

        // CopyBufferToImage v1 & v2
        const VkBufferImageCopy bic{0ULL, 0u, 0u, {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u}, {0, 0, 0}, {kDim, kDim, 1u}};
        rec.cmd_copy_buffer_to_image(h_bsrc, h_ia, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1u, &bic);
        const VkBufferImageCopy2 bic2{
            VK_STRUCTURE_TYPE_BUFFER_IMAGE_COPY_2, nullptr, 0ULL, 0u, 0u,
            {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u}, {0, 0, 0}, {kDim, kDim, 1u}};
        const VkCopyBufferToImageInfo2 cb2i{
            VK_STRUCTURE_TYPE_COPY_BUFFER_TO_IMAGE_INFO_2, nullptr, h_bsrc, h_ia,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1u, &bic2};
        rec.cmd_copy_buffer_to_image2(&cb2i);

        // Transition img_a -> TRANSFER_SRC_OPTIMAL
        const VkImageMemoryBarrier ia_src = mk_ibar(
            h_ia, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        rec.cmd_pipeline_barrier(
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
            0u, 0u, nullptr, 0u, nullptr, 1u, &ia_src);

        // CopyImageToBuffer v1 & v2
        rec.cmd_copy_image_to_buffer(h_ia, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, h_bdst, 1u, &bic);
        const VkCopyImageToBufferInfo2 ci2b{
            VK_STRUCTURE_TYPE_COPY_IMAGE_TO_BUFFER_INFO_2, nullptr, h_ia,
            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, h_bdst, 1u, &bic2};
        rec.cmd_copy_image_to_buffer2(&ci2b);

        // CopyImage v1 & v2
        const VkImageCopy ic{
            {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u}, {0, 0, 0},
            {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u}, {0, 0, 0}, {kDim, kDim, 1u}};
        rec.cmd_copy_image(h_ia, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, h_ib, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1u, &ic);
        const VkImageCopy2 ic2{
            VK_STRUCTURE_TYPE_IMAGE_COPY_2, nullptr,
            {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u}, {0, 0, 0},
            {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u}, {0, 0, 0}, {kDim, kDim, 1u}};
        const VkCopyImageInfo2 cii2{
            VK_STRUCTURE_TYPE_COPY_IMAGE_INFO_2, nullptr, h_ia, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            h_ib, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1u, &ic2};
        rec.cmd_copy_image2(&cii2);

        // BlitImage v1 & v2
        const VkImageBlit ibl{
            {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u}, {{0, 0, 0}, {static_cast<int32_t>(kDim), static_cast<int32_t>(kDim), 1}},
            {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u}, {{0, 0, 0}, {static_cast<int32_t>(kDim), static_cast<int32_t>(kDim), 1}}};
        rec.cmd_blit_image(
            h_ia, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, h_ib, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            1u, &ibl, VK_FILTER_LINEAR);
        const VkImageBlit2 ibl2{
            VK_STRUCTURE_TYPE_IMAGE_BLIT_2, nullptr,
            {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u}, {{0, 0, 0}, {static_cast<int32_t>(kDim), static_cast<int32_t>(kDim), 1}},
            {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u}, {{0, 0, 0}, {static_cast<int32_t>(kDim), static_cast<int32_t>(kDim), 1}}};
        const VkBlitImageInfo2 bii2{
            VK_STRUCTURE_TYPE_BLIT_IMAGE_INFO_2, nullptr, h_ia, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            h_ib, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1u, &ibl2, VK_FILTER_NEAREST};
        rec.cmd_blit_image2(&bii2);

        // Clear MSAA image via dynamic rendering then ResolveImage v1 & v2
        VkRenderingAttachmentInfo msaa_att{};
        msaa_att.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        msaa_att.imageView = reinterpret_cast<VkImageView>(static_cast<uintptr_t>(msaa_iv));
        msaa_att.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        msaa_att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        msaa_att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        VkRenderingInfo mri{};
        mri.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
        mri.renderArea = {{0, 0}, {kDim, kDim}};
        mri.layerCount = 1u;
        mri.colorAttachmentCount = 1u;
        mri.pColorAttachments = &msaa_att;
        rec.cmd_begin_rendering(&mri);
        rec.cmd_end_rendering();
        const VkImageMemoryBarrier im_src = mk_ibar(
            h_im, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        rec.cmd_pipeline_barrier(
            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
            0u, 0u, nullptr, 0u, nullptr, 1u, &im_src);
        const VkImageResolve ir{
            {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u}, {0, 0, 0},
            {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u}, {0, 0, 0}, {kDim, kDim, 1u}};
        rec.cmd_resolve_image(h_im, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, h_ir, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1u, &ir);
        const VkImageResolve2 ir2{
            VK_STRUCTURE_TYPE_IMAGE_RESOLVE_2, nullptr,
            {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u}, {0, 0, 0},
            {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u}, {0, 0, 0}, {kDim, kDim, 1u}};
        const VkResolveImageInfo2 rii2{
            VK_STRUCTURE_TYPE_RESOLVE_IMAGE_INFO_2, nullptr, h_im, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            h_ir, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1u, &ir2};
        rec.cmd_resolve_image2(&rii2);

        VK_CHECK(rec.end());
        send_ok(rec.build_blob_packet(cb, seq++));
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_pod<uint64_t>(fence));
            VK_CHECK(w.write_pod<uint64_t>(0ULL));
            VK_CHECK(w.write_pod<uint64_t>(0ULL));
            VK_CHECK(w.write_array<uint64_t>(std::array<uint64_t, 1>{cb}));
            VK_CHECK(w.write_pod<uint64_t>(0ULL));
            VK_CHECK(w.write_pod<uint8_t>(0u));
            send_ok(w.finish_packet(QIV_VK_OP_vkQueueSubmit, seq++));
        }
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_array<uint64_t>(std::array<uint64_t, 1>{fence}));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_pod<uint64_t>(5000ULL * 1000ULL * 1000ULL));
            send_ok(w.finish_packet(QIV_VK_OP_vkWaitForFences, seq++));
        }
        tdec.destroy_all();
    }

    // -------------------------------------------------------------------------
    // 7. S6.3 Events (v1 & v2), QueryPools, Fences, Semaphores & Indirect Draws/Dispatches
    // -------------------------------------------------------------------------
    {
        ScopedSeedDump seed_dump("seed_lavapipe_sync_events_queries.bin");
        qiv::gfx::VulkanWireDecoder sdec(svc);
        std::vector<uint8_t> rep;
        std::optional<qiv::gfx::VkWireReader> rr;
        uint64_t seq = 1ULL;

        auto send_ok = [&](const std::vector<uint8_t>& pkt) {
            VK_CHECK(dispatch_and_open(sdec, pkt, rep, rr).vk_result == VK_SUCCESS);
        };
        auto mk_buf = [&](uint64_t bytes, uint32_t usage) -> uint64_t {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(usage));
            VK_CHECK(w.write_pod<uint64_t>(bytes));
            VK_CHECK(w.write_pod<uint32_t>(VK_SHARING_MODE_EXCLUSIVE));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            send_ok(w.finish_packet(QIV_VK_OP_vkCreateBuffer, seq++));
            uint64_t id = 0ULL;
            VK_CHECK(rr->read_pod(id));
            return id;
        };
        auto mk_mem = [&](uint64_t bytes, uint32_t mtype) -> uint64_t {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint64_t>(bytes));
            VK_CHECK(w.write_pod<uint32_t>(mtype));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint64_t>(0ULL));
            send_ok(w.finish_packet(QIV_VK_OP_vkAllocateMemory, seq++));
            uint64_t id = 0ULL;
            VK_CHECK(rr->read_pod(id));
            return id;
        };
        auto destroy_h = [&](uint32_t op, uint64_t id) {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint64_t>(id));
            send_ok(w.finish_packet(op, seq++));
        };

        // Handshake
        {
            qiv::gfx::VkWireWriter w;
            const QivVkHandshakeRequest hs{};
            VK_CHECK(w.write_pod(hs));
            send_ok(w.finish_packet(QIV_VK_OP_QIV_QUERY_HOST_CAPS, seq++));
        }

        // Fence status + timeline semaphore WaitSemaphores + Event host ops
        uint64_t fence_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(VK_FENCE_CREATE_SIGNALED_BIT));
            send_ok(w.finish_packet(QIV_VK_OP_vkCreateFence, seq++));
            VK_CHECK(rr->read_pod(fence_id));
        }
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint64_t>(fence_id));
            send_ok(w.finish_packet(QIV_VK_OP_vkGetFenceStatus, seq++));
        }
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_array<uint64_t>(std::array<uint64_t, 1>{fence_id}));
            send_ok(w.finish_packet(QIV_VK_OP_vkResetFences, seq++));
        }
        uint64_t tsem = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(VK_SEMAPHORE_TYPE_TIMELINE));
            VK_CHECK(w.write_pod<uint64_t>(1ULL));
            send_ok(w.finish_packet(QIV_VK_OP_vkCreateSemaphore, seq++));
            VK_CHECK(rr->read_pod(tsem));
        }
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_array<uint64_t>(std::array<uint64_t, 1>{tsem}));
            VK_CHECK(w.write_array<uint64_t>(std::array<uint64_t, 1>{1ULL}));
            VK_CHECK(w.write_pod<uint64_t>(1000ULL * 1000ULL));
            send_ok(w.finish_packet(QIV_VK_OP_vkWaitSemaphores, seq++));
        }
        uint64_t ev1 = 0ULL;
        uint64_t ev2 = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(0u));
            send_ok(w.finish_packet(QIV_VK_OP_vkCreateEvent, seq++));
            VK_CHECK(rr->read_pod(ev1));
        }
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(0u));
            send_ok(w.finish_packet(QIV_VK_OP_vkCreateEvent, seq++));
            VK_CHECK(rr->read_pod(ev2));
        }
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint64_t>(ev1));
            send_ok(w.finish_packet(QIV_VK_OP_vkSetEvent, seq++));
        }
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint64_t>(ev1));
            VK_CHECK(dispatch_and_open(sdec, w.finish_packet(QIV_VK_OP_vkGetEventStatus, seq++), rep, rr).vk_result ==
                     VK_EVENT_SET);
        }
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint64_t>(ev1));
            send_ok(w.finish_packet(QIV_VK_OP_vkResetEvent, seq++));
        }

        // QueryPools (timestamp + occlusion) + host ResetQueryPool
        uint64_t qp_ts = 0ULL;
        uint64_t qp_occ = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(VK_QUERY_TYPE_TIMESTAMP));
            VK_CHECK(w.write_pod<uint32_t>(4u));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            send_ok(w.finish_packet(QIV_VK_OP_vkCreateQueryPool, seq++));
            VK_CHECK(rr->read_pod(qp_ts));
        }
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(VK_QUERY_TYPE_OCCLUSION));
            VK_CHECK(w.write_pod<uint32_t>(2u));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            send_ok(w.finish_packet(QIV_VK_OP_vkCreateQueryPool, seq++));
            VK_CHECK(rr->read_pod(qp_occ));
        }
        if (en12.hostQueryReset == VK_TRUE) {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint64_t>(qp_ts));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(4u));
            send_ok(w.finish_packet(QIV_VK_OP_vkResetQueryPool, seq++));
        }

        // Indirect + query-dst + storage buffers + compute pipeline for DispatchIndirect & DispatchBase
        const uint64_t ind_buf = mk_buf(4096ULL, VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT);
        const uint64_t qdst_buf = mk_buf(256ULL, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
        const uint64_t sbuf = mk_buf(256ULL, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
        const uint64_t bmem = mk_mem(65536ULL, 1u);
        {
            const std::array<qiv::gfx::vk_wire::WireBindMemoryEntry, 3> bs = {{
                {ind_buf, bmem, 0ULL},
                {qdst_buf, bmem, 8192ULL},
                {sbuf, bmem, 16384ULL},
            }};
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_array<qiv::gfx::vk_wire::WireBindMemoryEntry>(bs));
            send_ok(w.finish_packet(QIV_VK_OP_vkBindBufferMemory2, seq++));
        }
        // Populate indirect buffer:
        //   0: VkDispatchIndirectCommand {1,1,1}
        //  64: VkDrawIndirectCommand {3,1,0,0}
        // 128: VkDrawIndexedIndirectCommand {3,1,0,0,0}
        // 192: uint32_t drawCount = 1
        {
            std::array<uint8_t, 256> ind_bytes{};
            const VkDispatchIndirectCommand dc{1u, 1u, 1u};
            const VkDrawIndirectCommand dr{3u, 1u, 0u, 0u};
            const VkDrawIndexedIndirectCommand dri{3u, 1u, 0u, 0, 0u};
            const uint32_t cnt = 1u;
            std::memcpy(ind_bytes.data() + 0u, &dc, sizeof(dc));
            std::memcpy(ind_bytes.data() + 64u, &dr, sizeof(dr));
            std::memcpy(ind_bytes.data() + 128u, &dri, sizeof(dri));
            std::memcpy(ind_bytes.data() + 192u, &cnt, sizeof(cnt));
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint64_t>(bmem));
            VK_CHECK(w.write_pod<uint64_t>(0ULL));
            VK_CHECK(w.write_bytes(ind_bytes.data(), ind_bytes.size()));
            send_ok(w.finish_packet(QIV_VK_OP_QIV_MEMORY_UPLOAD, seq++));
        }

        // Minimal compute pipeline for DispatchIndirect & DispatchBase
        uint64_t cs_mod = 0ULL;
        {
            const auto spv = make_compute_double_plus_seven_spirv();
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_bytes(spv.data(), spv.size() * sizeof(uint32_t)));
            send_ok(w.finish_packet(QIV_VK_OP_vkCreateShaderModule, seq++));
            VK_CHECK(rr->read_pod(cs_mod));
        }
        uint64_t cdsl = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(VK_DESCRIPTOR_TYPE_STORAGE_BUFFER));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_pod<uint32_t>(VK_SHADER_STAGE_COMPUTE_BIT));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            send_ok(w.finish_packet(QIV_VK_OP_vkCreateDescriptorSetLayout, seq++));
            VK_CHECK(rr->read_pod(cdsl));
        }
        uint64_t cpl = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_array<uint64_t>(std::array<uint64_t, 1>{cdsl}));
            VK_CHECK(w.write_pod<uint64_t>(0ULL));
            send_ok(w.finish_packet(QIV_VK_OP_vkCreatePipelineLayout, seq++));
            VK_CHECK(rr->read_pod(cpl));
        }
        uint64_t cdp = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            const std::array<qiv::gfx::vk_wire::WireDescriptorPoolSize, 1> ps = {{
                {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1u},
            }};
            VK_CHECK(w.write_array<qiv::gfx::vk_wire::WireDescriptorPoolSize>(ps));
            send_ok(w.finish_packet(QIV_VK_OP_vkCreateDescriptorPool, seq++));
            VK_CHECK(rr->read_pod(cdp));
        }
        uint64_t cds = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint64_t>(cdp));
            VK_CHECK(w.write_array<uint64_t>(std::array<uint64_t, 1>{cdsl}));
            send_ok(w.finish_packet(QIV_VK_OP_vkAllocateDescriptorSets, seq++));
            auto ids = rr->read_array<uint64_t>(2u);
            VK_CHECK(ids.has_value() && ids->size() == 1u);
            cds = (*ids)[0];
        }
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_pod<uint64_t>(cds));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_pod<uint32_t>(VK_DESCRIPTOR_TYPE_STORAGE_BUFFER));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_pod(qiv::gfx::vk_wire::WireDescriptorBufferInfo{sbuf, 0ULL, 256ULL}));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            send_ok(w.finish_packet(QIV_VK_OP_vkUpdateDescriptorSets, seq++));
        }
        uint64_t cpipe = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint64_t>(0ULL));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(VK_SHADER_STAGE_COMPUTE_BIT));
            VK_CHECK(w.write_pod<uint64_t>(cs_mod));
            VK_CHECK(w.write_string("main"));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint64_t>(cpl));
            VK_CHECK(w.write_pod<uint64_t>(0ULL));
            VK_CHECK(w.write_pod<int32_t>(-1));
            send_ok(w.finish_packet(QIV_VK_OP_vkCreateComputePipelines, seq++));
            auto ids = rr->read_array<uint64_t>(2u);
            VK_CHECK(ids.has_value() && ids->size() == 1u);
            cpipe = (*ids)[0];
        }

        // Minimal dynamic-rendering graphics pipeline + vertex/index/texture resources for indirect draws & occlusion query
        const uint64_t vbuf = mk_buf(256ULL, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
        const uint64_t ibuf = mk_buf(64ULL, VK_BUFFER_USAGE_INDEX_BUFFER_BIT);
        {
            const std::array<qiv::gfx::vk_wire::WireBindMemoryEntry, 2> bs = {{
                {vbuf, bmem, 24576ULL},
                {ibuf, bmem, 32768ULL},
            }};
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_array<qiv::gfx::vk_wire::WireBindMemoryEntry>(bs));
            send_ok(w.finish_packet(QIV_VK_OP_vkBindBufferMemory2, seq++));
        }
        auto mk_img_s = [&](uint32_t usage) -> uint64_t {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(VK_IMAGE_TYPE_2D));
            VK_CHECK(w.write_pod<uint32_t>(VK_FORMAT_R8G8B8A8_UNORM));
            VK_CHECK(w.write_pod<uint32_t>(8u));
            VK_CHECK(w.write_pod<uint32_t>(8u));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_pod<uint32_t>(VK_SAMPLE_COUNT_1_BIT));
            VK_CHECK(w.write_pod<uint32_t>(VK_IMAGE_TILING_OPTIMAL));
            VK_CHECK(w.write_pod<uint32_t>(usage));
            VK_CHECK(w.write_pod<uint32_t>(VK_SHARING_MODE_EXCLUSIVE));
            VK_CHECK(w.write_pod<uint32_t>(VK_IMAGE_LAYOUT_UNDEFINED));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            send_ok(w.finish_packet(QIV_VK_OP_vkCreateImage, seq++));
            uint64_t id = 0ULL;
            VK_CHECK(rr->read_pod(id));
            return id;
        };
        const uint64_t rt_img = mk_img_s(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
        const uint64_t tx_img = mk_img_s(VK_IMAGE_USAGE_SAMPLED_BIT);
        const uint64_t rt_mem = mk_mem(65536ULL, 0u);
        const uint64_t tx_mem = mk_mem(65536ULL, 0u);
        {
            const std::array<qiv::gfx::vk_wire::WireBindMemoryEntry, 2> ib = {{{rt_img, rt_mem, 0ULL}, {tx_img, tx_mem, 0ULL}}};
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_array<qiv::gfx::vk_wire::WireBindMemoryEntry>(ib));
            send_ok(w.finish_packet(QIV_VK_OP_vkBindImageMemory2, seq++));
        }
        auto mk_iv_s = [&](uint64_t iid) -> uint64_t {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint64_t>(iid));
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
            send_ok(w.finish_packet(QIV_VK_OP_vkCreateImageView, seq++));
            uint64_t id = 0ULL;
            VK_CHECK(rr->read_pod(id));
            return id;
        };
        const uint64_t rt_iv = mk_iv_s(rt_img);
        const uint64_t tx_iv = mk_iv_s(tx_img);
        uint64_t gsamp = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(VK_FILTER_NEAREST));
            VK_CHECK(w.write_pod<uint32_t>(VK_FILTER_NEAREST));
            VK_CHECK(w.write_pod<uint32_t>(VK_SAMPLER_MIPMAP_MODE_NEAREST));
            VK_CHECK(w.write_pod<uint32_t>(VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE));
            VK_CHECK(w.write_pod<uint32_t>(VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE));
            VK_CHECK(w.write_pod<uint32_t>(VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE));
            VK_CHECK(w.write_pod<float>(0.0f));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<float>(1.0f));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(VK_COMPARE_OP_ALWAYS));
            VK_CHECK(w.write_pod<float>(0.0f));
            VK_CHECK(w.write_pod<float>(0.0f));
            VK_CHECK(w.write_pod<uint32_t>(VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            send_ok(w.finish_packet(QIV_VK_OP_vkCreateSampler, seq++));
            VK_CHECK(rr->read_pod(gsamp));
        }
        uint64_t gdsl = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_pod<uint32_t>(VK_SHADER_STAGE_FRAGMENT_BIT));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            send_ok(w.finish_packet(QIV_VK_OP_vkCreateDescriptorSetLayout, seq++));
            VK_CHECK(rr->read_pod(gdsl));
        }
        uint64_t gpl = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_array<uint64_t>(std::array<uint64_t, 1>{gdsl}));
            VK_CHECK(w.write_pod<uint64_t>(0ULL));
            send_ok(w.finish_packet(QIV_VK_OP_vkCreatePipelineLayout, seq++));
            VK_CHECK(rr->read_pod(gpl));
        }
        uint64_t gdp = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            const std::array<qiv::gfx::vk_wire::WireDescriptorPoolSize, 1> ps = {{
                {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u},
            }};
            VK_CHECK(w.write_array<qiv::gfx::vk_wire::WireDescriptorPoolSize>(ps));
            send_ok(w.finish_packet(QIV_VK_OP_vkCreateDescriptorPool, seq++));
            VK_CHECK(rr->read_pod(gdp));
        }
        uint64_t gds = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint64_t>(gdp));
            VK_CHECK(w.write_array<uint64_t>(std::array<uint64_t, 1>{gdsl}));
            send_ok(w.finish_packet(QIV_VK_OP_vkAllocateDescriptorSets, seq++));
            auto ids = rr->read_array<uint64_t>(2u);
            VK_CHECK(ids.has_value() && ids->size() == 1u);
            gds = (*ids)[0];
        }
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_pod<uint64_t>(gds));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_pod<uint32_t>(VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod(qiv::gfx::vk_wire::WireDescriptorImageInfo{
                gsamp, tx_iv, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0u}));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            send_ok(w.finish_packet(QIV_VK_OP_vkUpdateDescriptorSets, seq++));
        }
        auto mk_sh_s = [&](const std::vector<uint32_t>& spv) -> uint64_t {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_bytes(spv.data(), spv.size() * sizeof(uint32_t)));
            send_ok(w.finish_packet(QIV_VK_OP_vkCreateShaderModule, seq++));
            uint64_t id = 0ULL;
            VK_CHECK(rr->read_pod(id));
            return id;
        };
        const uint64_t gvs = mk_sh_s(make_quad_vert_spirv());
        const uint64_t gfs = mk_sh_s(make_quad_frag_spirv());
        uint64_t gpipe = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint64_t>(0ULL));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(2u));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(VK_SHADER_STAGE_VERTEX_BIT));
            VK_CHECK(w.write_pod<uint64_t>(gvs));
            VK_CHECK(w.write_string("main"));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(VK_SHADER_STAGE_FRAGMENT_BIT));
            VK_CHECK(w.write_pod<uint64_t>(gfs));
            VK_CHECK(w.write_string("main"));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            // Vertex input
            VK_CHECK(w.write_pod<uint8_t>(1u));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            const std::array<qiv::gfx::vk_wire::WireVertexInputBinding, 1> vbs = {{{0u, 20u, VK_VERTEX_INPUT_RATE_VERTEX}}};
            const std::array<qiv::gfx::vk_wire::WireVertexInputAttribute, 2> vas = {{
                {0u, 0u, VK_FORMAT_R32G32B32_SFLOAT, 0u},
                {1u, 0u, VK_FORMAT_R32G32_SFLOAT, 12u},
            }};
            VK_CHECK(w.write_array<qiv::gfx::vk_wire::WireVertexInputBinding>(vbs));
            VK_CHECK(w.write_array<qiv::gfx::vk_wire::WireVertexInputAttribute>(vas));
            // Input assembly
            VK_CHECK(w.write_pod<uint8_t>(1u));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            // Tess: none
            VK_CHECK(w.write_pod<uint8_t>(0u));
            // Viewport: static 8x8
            VK_CHECK(w.write_pod<uint8_t>(1u));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_array<qiv::gfx::vk_wire::WireViewport>(std::array<qiv::gfx::vk_wire::WireViewport, 1>{{{0.0f, 0.0f, 8.0f, 8.0f, 0.0f, 1.0f}}}));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_array<qiv::gfx::vk_wire::WireRect2D>(std::array<qiv::gfx::vk_wire::WireRect2D, 1>{{{0, 0, 8u, 8u}}}));
            // Rasterization
            VK_CHECK(w.write_pod<uint8_t>(1u));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(VK_POLYGON_MODE_FILL));
            VK_CHECK(w.write_pod<uint32_t>(VK_CULL_MODE_NONE));
            VK_CHECK(w.write_pod<uint32_t>(VK_FRONT_FACE_COUNTER_CLOCKWISE));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<float>(0.0f));
            VK_CHECK(w.write_pod<float>(0.0f));
            VK_CHECK(w.write_pod<float>(0.0f));
            VK_CHECK(w.write_pod<float>(1.0f));
            // MSAA
            VK_CHECK(w.write_pod<uint8_t>(1u));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(VK_SAMPLE_COUNT_1_BIT));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<float>(1.0f));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint64_t>(0ULL));
            // Depth-stencil: none
            VK_CHECK(w.write_pod<uint8_t>(0u));
            // Color blend
            VK_CHECK(w.write_pod<uint8_t>(1u));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(VK_LOGIC_OP_COPY));
            VK_CHECK(w.write_pod(std::array<float, 4>{0.0f, 0.0f, 0.0f, 0.0f}));
            VK_CHECK(w.write_array<qiv::gfx::vk_wire::WireColorBlendAttachment>(
                std::array<qiv::gfx::vk_wire::WireColorBlendAttachment, 1>{{
                    {0u, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, VK_BLEND_OP_ADD,
                     VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, VK_BLEND_OP_ADD, 0xFu}}}));
            // Dynamic: none
            VK_CHECK(w.write_pod<uint8_t>(0u));
            VK_CHECK(w.write_pod<uint64_t>(gpl));
            VK_CHECK(w.write_pod<uint64_t>(0ULL)); // dynamic rendering (rp = 0)
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint64_t>(0ULL));
            VK_CHECK(w.write_pod<int32_t>(-1));
            VK_CHECK(w.write_pod<uint8_t>(1u)); // has VkPipelineRenderingCreateInfo
            VK_CHECK(w.write_pod<uint32_t>(0u)); // viewMask
            VK_CHECK(w.write_array<uint32_t>(std::array<uint32_t, 1>{VK_FORMAT_R8G8B8A8_UNORM}));
            VK_CHECK(w.write_pod<uint32_t>(VK_FORMAT_UNDEFINED));
            VK_CHECK(w.write_pod<uint32_t>(VK_FORMAT_UNDEFINED));
            send_ok(w.finish_packet(QIV_VK_OP_vkCreateGraphicsPipelines, seq++));
            auto ids = rr->read_array<uint64_t>(2u);
            VK_CHECK(ids.has_value() && ids->size() == 1u);
            gpipe = (*ids)[0];
        }

        uint64_t cp = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            send_ok(w.finish_packet(QIV_VK_OP_vkCreateCommandPool, seq++));
            VK_CHECK(rr->read_pod(cp));
        }
        uint64_t cb = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint64_t>(cp));
            VK_CHECK(w.write_pod<uint32_t>(VK_COMMAND_BUFFER_LEVEL_PRIMARY));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            send_ok(w.finish_packet(QIV_VK_OP_vkAllocateCommandBuffers, seq++));
            auto ids = rr->read_array<uint64_t>(2u);
            VK_CHECK(ids.has_value() && ids->size() == 1u);
            cb = (*ids)[0];
        }

        qiv::vk::QivVkCmdRecorder rec;
        VK_CHECK(rec.begin(VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr));
        const auto h_ev1 = reinterpret_cast<VkEvent>(static_cast<uintptr_t>(ev1));
        const auto h_ev2 = reinterpret_cast<VkEvent>(static_cast<uintptr_t>(ev2));
        const auto h_qts = reinterpret_cast<VkQueryPool>(static_cast<uintptr_t>(qp_ts));
        const auto h_qoc = reinterpret_cast<VkQueryPool>(static_cast<uintptr_t>(qp_occ));
        const auto h_ind = reinterpret_cast<VkBuffer>(static_cast<uintptr_t>(ind_buf));
        const auto h_qdst = reinterpret_cast<VkBuffer>(static_cast<uintptr_t>(qdst_buf));

        // Events v1 & v2
        rec.cmd_set_event(h_ev1, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT);
        rec.cmd_wait_events(1u, &h_ev1, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                            0u, nullptr, 0u, nullptr, 0u, nullptr);
        rec.cmd_reset_event(h_ev1, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        VkMemoryBarrier2 mb2{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, nullptr,
                             VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, 0ULL,
                             VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, 0ULL};
        VkDependencyInfo dep2{VK_STRUCTURE_TYPE_DEPENDENCY_INFO, nullptr, 0u, 1u, &mb2, 0u, nullptr, 0u, nullptr};
        rec.cmd_set_event2(h_ev2, &dep2);
        rec.cmd_wait_events2(1u, &h_ev2, &dep2);
        rec.cmd_reset_event2(h_ev2, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT);

        // Queries + device mask + compute DispatchIndirect & DispatchBase
        rec.cmd_reset_query_pool(h_qts, 0u, 4u);
        rec.cmd_reset_query_pool(h_qoc, 0u, 2u);
        rec.cmd_write_timestamp(VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, h_qts, 0u);
        rec.cmd_write_timestamp2(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, h_qts, 1u);
        rec.cmd_set_device_mask(1u);
        rec.cmd_bind_pipeline(VK_PIPELINE_BIND_POINT_COMPUTE, reinterpret_cast<VkPipeline>(static_cast<uintptr_t>(cpipe)));
        const VkDescriptorSet h_cds = reinterpret_cast<VkDescriptorSet>(static_cast<uintptr_t>(cds));
        rec.cmd_bind_descriptor_sets(
            VK_PIPELINE_BIND_POINT_COMPUTE,
            reinterpret_cast<VkPipelineLayout>(static_cast<uintptr_t>(cpl)),
            0u, 1u, &h_cds, 0u, nullptr);
        rec.cmd_dispatch_indirect(h_ind, 0ULL);
        rec.cmd_dispatch_base(0u, 0u, 0u, 1u, 1u, 1u);

        // Transition rt_img & tx_img, begin dynamic rendering, occlusion query, indirect draws (all 4)
        VkImageMemoryBarrier2 ibs[2]{};
        ibs[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        ibs[0].srcStageMask = VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT;
        ibs[0].dstStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        ibs[0].dstAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
        ibs[0].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        ibs[0].newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        ibs[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        ibs[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        ibs[0].image = reinterpret_cast<VkImage>(static_cast<uintptr_t>(rt_img));
        ibs[0].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
        ibs[1] = ibs[0];
        ibs[1].dstStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
        ibs[1].dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
        ibs[1].newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        ibs[1].image = reinterpret_cast<VkImage>(static_cast<uintptr_t>(tx_img));
        VkDependencyInfo img_dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO, nullptr, 0u, 0u, nullptr, 0u, nullptr, 2u, ibs};
        rec.cmd_pipeline_barrier2(&img_dep);

        VkRenderingAttachmentInfo rta{};
        rta.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        rta.imageView = reinterpret_cast<VkImageView>(static_cast<uintptr_t>(rt_iv));
        rta.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        rta.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        rta.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        VkRenderingInfo gri{VK_STRUCTURE_TYPE_RENDERING_INFO, nullptr, 0u, {{0, 0}, {8u, 8u}}, 1u, 0u, 1u, &rta, nullptr, nullptr};
        rec.cmd_begin_rendering(&gri);
        rec.cmd_bind_pipeline(VK_PIPELINE_BIND_POINT_GRAPHICS, reinterpret_cast<VkPipeline>(static_cast<uintptr_t>(gpipe)));
        const VkDescriptorSet h_gds = reinterpret_cast<VkDescriptorSet>(static_cast<uintptr_t>(gds));
        rec.cmd_bind_descriptor_sets(
            VK_PIPELINE_BIND_POINT_GRAPHICS,
            reinterpret_cast<VkPipelineLayout>(static_cast<uintptr_t>(gpl)),
            0u, 1u, &h_gds, 0u, nullptr);
        const VkBuffer h_vb = reinterpret_cast<VkBuffer>(static_cast<uintptr_t>(vbuf));
        const VkDeviceSize vb_off = 0ULL;
        rec.cmd_bind_vertex_buffers(0u, 1u, &h_vb, &vb_off);
        rec.cmd_bind_index_buffer(reinterpret_cast<VkBuffer>(static_cast<uintptr_t>(ibuf)), 0ULL, VK_INDEX_TYPE_UINT16);
        rec.cmd_begin_query(h_qoc, 0u, 0u);
        rec.cmd_draw_indirect(h_ind, 64ULL, 1u, sizeof(VkDrawIndirectCommand));
        rec.cmd_draw_indexed_indirect(h_ind, 128ULL, 1u, sizeof(VkDrawIndexedIndirectCommand));
        if ((svc.host_caps.vk12_feature_bits & qiv::gfx::kVk12FeatDrawIndirectCount) != 0ULL) {
            rec.cmd_draw_indirect_count(h_ind, 64ULL, h_ind, 192ULL, 1u, sizeof(VkDrawIndirectCommand));
            rec.cmd_draw_indexed_indirect_count(h_ind, 128ULL, h_ind, 192ULL, 1u, sizeof(VkDrawIndexedIndirectCommand));
        }
        rec.cmd_end_query(h_qoc, 0u);
        rec.cmd_end_rendering();
        rec.cmd_copy_query_pool_results(
            h_qts, 0u, 2u, h_qdst, 0ULL, 8ULL, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);

        VK_CHECK(rec.end());
        send_ok(rec.build_blob_packet(cb, seq++));
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_pod<uint64_t>(fence_id));
            VK_CHECK(w.write_pod<uint64_t>(0ULL));
            VK_CHECK(w.write_pod<uint64_t>(0ULL));
            VK_CHECK(w.write_array<uint64_t>(std::array<uint64_t, 1>{cb}));
            VK_CHECK(w.write_pod<uint64_t>(0ULL));
            VK_CHECK(w.write_pod<uint8_t>(0u));
            send_ok(w.finish_packet(QIV_VK_OP_vkQueueSubmit, seq++));
        }
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_array<uint64_t>(std::array<uint64_t, 1>{fence_id}));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_pod<uint64_t>(5000ULL * 1000ULL * 1000ULL));
            send_ok(w.finish_packet(QIV_VK_OP_vkWaitForFences, seq++));
        }
        // Host GetQueryPoolResults on timestamp + occlusion pools
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint64_t>(qp_ts));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(2u));
            VK_CHECK(w.write_pod<uint64_t>(16ULL));
            VK_CHECK(w.write_pod<uint64_t>(8ULL));
            VK_CHECK(w.write_pod<uint32_t>(VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT));
            send_ok(w.finish_packet(QIV_VK_OP_vkGetQueryPoolResults, seq++));
        }
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint64_t>(qp_occ));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_pod<uint64_t>(8ULL));
            VK_CHECK(w.write_pod<uint64_t>(8ULL));
            VK_CHECK(w.write_pod<uint32_t>(VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT));
            send_ok(w.finish_packet(QIV_VK_OP_vkGetQueryPoolResults, seq++));
        }
        destroy_h(QIV_VK_OP_vkDestroyQueryPool, qp_occ);
        destroy_h(QIV_VK_OP_vkDestroyQueryPool, qp_ts);
        destroy_h(QIV_VK_OP_vkDestroyEvent, ev2);
        destroy_h(QIV_VK_OP_vkDestroyEvent, ev1);
        destroy_h(QIV_VK_OP_vkDestroySemaphore, tsem);
        destroy_h(QIV_VK_OP_vkDestroyFence, fence_id);
        sdec.destroy_all();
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

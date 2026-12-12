// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <catch2/catch_test_macros.hpp>

#include <qiv/gfx/vk_wire_codec.hpp>
#include "vk_qiv_opcodes.h"
#include "vk_qiv_pod_codecs.hpp"
#include "vk_qiv_wire.hpp"

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <string_view>
#include <vector>

TEST_CASE("VkWireWriter and VkWireReader round-trip packets and reject overflow/truncation", "[gfx][vk_codec]") {
    using qiv::gfx::VkWireReader;
    using qiv::gfx::VkWireWriter;

    // 1. Valid packet with QIV_VK_OP_QIV_QUERY_HOST_CAPS, POD struct, byte slice, and array round-trips cleanly.
    QivVkHostCapsPayload caps_in{};
    caps_in.api_version = (1u << 22) | (3u << 12);
    caps_in.vendor_id = 0x10DEu;
    caps_in.device_id = 0x2684u;
    caps_in.feature_bits = qiv::gfx::kVkFeatSamplerAnisotropy | qiv::gfx::kVkFeatTextureCompressionBC;
    caps_in.vk12_feature_bits = qiv::gfx::kVk12FeatTimelineSemaphore;
    caps_in.vk13_feature_bits = qiv::gfx::kVk13FeatDynamicRendering | qiv::gfx::kVk13FeatSynchronization2;
    caps_in.ext_bits = qiv::gfx::kVkExtDynamicRendering | qiv::gfx::kVkExtSynchronization2 |
                       qiv::gfx::kVkExtTimelineSemaphore | qiv::gfx::kVkExtTranscodeASTC_LDR;
    caps_in.device_local_heap_bytes = 8ULL * 1024ULL * 1024ULL * 1024ULL;
    caps_in.host_visible_heap_bytes = 4ULL * 1024ULL * 1024ULL * 1024ULL;
    caps_in.max_image_dimension_2d = 16384u;
    std::snprintf(caps_in.device_name, sizeof(caps_in.device_name), "%s", "QivTestHostGPU");

    const std::array<uint8_t, 5> slice_in = {0x11u, 0x22u, 0x33u, 0x44u, 0x55u};
    const std::array<uint32_t, 3> arr_in = {101u, 202u, 303u};
    QivVkPodCmdDraw draw_in{};
    draw_in.vertexCount = 36u;
    draw_in.instanceCount = 2u;
    draw_in.firstVertex = 4u;
    draw_in.firstInstance = 1u;

    VkWireWriter writer;
    REQUIRE(writer.write_pod(caps_in));
    REQUIRE(writer.write_bytes(slice_in));
    REQUIRE(writer.write_array<uint32_t>(arr_in));
    REQUIRE(writer.write_pod(draw_in));

    const std::vector<uint8_t> pkt = writer.finish_packet(QIV_VK_OP_QIV_QUERY_HOST_CAPS, 777ULL);
    REQUIRE(pkt.size() >= sizeof(QivVkPacketHeader));

    QivVkPacketHeader hdr{};
    auto reader_opt = VkWireReader::open_packet(pkt, hdr);
    REQUIRE(reader_opt.has_value());
    REQUIRE(hdr.opcode == QIV_VK_OP_QIV_QUERY_HOST_CAPS);
    REQUIRE(hdr.packet_len == pkt.size());
    REQUIRE(hdr.sync_id == 777ULL);

    VkWireReader& reader = *reader_opt;
    QivVkHostCapsPayload caps_out{};
    REQUIRE(reader.read_pod(caps_out));
    REQUIRE(std::memcmp(&caps_in, &caps_out, sizeof(caps_in)) == 0);

    std::span<const uint8_t> slice_out;
    REQUIRE(reader.read_bytes(slice_out));
    REQUIRE(slice_out.size() == slice_in.size());
    REQUIRE(std::memcmp(slice_out.data(), slice_in.data(), slice_in.size()) == 0);

    auto arr_out = reader.read_array<uint32_t>(16u);
    REQUIRE(arr_out.has_value());
    REQUIRE(arr_out->size() == arr_in.size());
    REQUIRE((*arr_out)[0] == 101u);
    REQUIRE((*arr_out)[2] == 303u);

    QivVkPodCmdDraw draw_out{};
    REQUIRE(reader.read_pod(draw_out));
    REQUIRE(draw_out.vertexCount == 36u);
    REQUIRE(draw_out.instanceCount == 2u);
    REQUIRE(draw_out.firstVertex == 4u);
    REQUIRE(draw_out.firstInstance == 1u);
    REQUIRE(reader.at_end());

    // 2. Truncated buffer (< sizeof(QivVkPacketHeader) or < payload size) fails cleanly.
    const std::array<uint8_t, 8> too_short{};
    QivVkPacketHeader tmp_hdr{};
    REQUIRE_FALSE(VkWireReader::open_packet(too_short, tmp_hdr).has_value());

    const std::vector<uint8_t> truncated_pkt(pkt.begin(), pkt.begin() + static_cast<std::ptrdiff_t>(sizeof(QivVkPacketHeader) + 4u));
    REQUIRE_FALSE(VkWireReader::open_packet(truncated_pkt, tmp_hdr).has_value());

    VkWireReader short_payload(std::span<const uint8_t>(pkt).subspan(sizeof(QivVkPacketHeader), 8u));
    QivVkHostCapsPayload caps_fail{};
    REQUIRE_FALSE(short_payload.read_pod(caps_fail));
    REQUIRE_FALSE(short_payload.ok());

    VkWireWriter trunc_bytes_w;
    REQUIRE(trunc_bytes_w.write_pod<uint32_t>(64u));
    REQUIRE(trunc_bytes_w.write_pod<uint32_t>(0x12345678u));
    const auto trunc_bytes_pkt = trunc_bytes_w.finish_packet(QIV_VK_OP_QIV_CMD_BUFFER_BLOB, 1ULL);
    auto trunc_r = VkWireReader::open_packet(trunc_bytes_pkt, tmp_hdr);
    REQUIRE(trunc_r.has_value());
    std::span<const uint8_t> bad_slice;
    REQUIRE_FALSE(trunc_r->read_bytes(bad_slice));

    // 3. Array count exceeding max_count or causing count * sizeof(T) uint64 overflow fails read_array cleanly (Review Focus #1).
    {
        VkWireWriter arr_w;
        const std::array<uint32_t, 10> ten = {0u, 1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u, 9u};
        REQUIRE(arr_w.write_array<uint32_t>(ten));
        const auto arr_pkt = arr_w.finish_packet(QIV_VK_OP_QIV_MEMORY_UPLOAD, 2ULL);
        auto arr_r = VkWireReader::open_packet(arr_pkt, tmp_hdr);
        REQUIRE(arr_r.has_value());
        REQUIRE_FALSE(arr_r->read_array<uint32_t>(4u).has_value());
        REQUIRE_FALSE(arr_r->ok());
    }
    {
        VkWireWriter ovf_w;
        const uint64_t huge_count = (std::numeric_limits<uint64_t>::max() / sizeof(uint64_t)) + 1ULL;
        REQUIRE(ovf_w.write_pod<uint64_t>(huge_count));
        const auto ovf_pkt = ovf_w.finish_packet(QIV_VK_OP_QIV_MEMORY_UPLOAD, 3ULL);
        auto ovf_r = VkWireReader::open_packet(ovf_pkt, tmp_hdr);
        REQUIRE(ovf_r.has_value());
        REQUIRE_FALSE(ovf_r->read_array<uint64_t>(std::numeric_limits<size_t>::max()).has_value());
        REQUIRE_FALSE(ovf_r->ok());
    }
    {
        uint64_t mul_out = 0ULL;
        REQUIRE_FALSE(qiv::gfx::checked_mul_u64(0x80000000ULL, 1ULL << 33, mul_out));
        REQUIRE(qiv::gfx::checked_mul_u64(4096ULL, 4096ULL, mul_out));
        REQUIRE(mul_out == 16777216ULL);
    }

    // 4. Packet size > kMaxVkPacketBytes (64 MiB) is rejected by validate_vk_packet_header.
    {
        std::vector<uint8_t> hdr_only(sizeof(QivVkPacketHeader), 0u);
        QivVkPacketHeader oversized{};
        oversized.opcode = QIV_VK_OP_QIV_MEMORY_UPLOAD;
        oversized.packet_len = qiv::gfx::kMaxVkPacketBytes + 1u;
        oversized.sync_id = 9ULL;
        std::memcpy(hdr_only.data(), &oversized, sizeof(oversized));
        REQUIRE_FALSE(qiv::gfx::validate_vk_packet_header(hdr_only.data(), hdr_only.size(), tmp_hdr));
    }

    // 5. All QIV_VK_OP_QIV_* helper opcodes pass qiv_vk_opcode_is_valid(), while gap opcodes fail.
    REQUIRE(QIV_VK_OP_EXT_BASE == 29000u);
    REQUIRE(qiv_vk_opcode_is_valid(QIV_VK_OP_QIV_QUERY_HOST_CAPS) != 0);
    REQUIRE(qiv_vk_opcode_is_valid(QIV_VK_OP_QIV_MEMORY_UPLOAD) != 0);
    REQUIRE(qiv_vk_opcode_is_valid(QIV_VK_OP_QIV_MEMORY_DOWNLOAD) != 0);
    REQUIRE(qiv_vk_opcode_is_valid(QIV_VK_OP_QIV_CMD_BUFFER_BLOB) != 0);
    REQUIRE(qiv_vk_opcode_is_valid(QIV_VK_OP_QIV_BIND_ANDROID_COLOR_BUFFER) != 0);
    REQUIRE(qiv_vk_opcode_is_valid(QIV_VK_OP_QIV_SIGNAL_RELEASE_ANDROID_IMAGE) != 0);
    REQUIRE(qiv_vk_opcode_is_valid(QIV_VK_OP_QIV_ACQUIRE_ANDROID_IMAGE) != 0);

    REQUIRE(qiv_vk_opcode_is_valid(QIV_VK_OP_BASE - 1u) == 0);
    REQUIRE(qiv_vk_opcode_is_valid(QIV_VK_OP_LAST + 1u) == 0);
    REQUIRE(qiv_vk_opcode_is_valid(QIV_VK_OP_EXT_BASE - 1u) == 0);
    REQUIRE(qiv_vk_opcode_is_valid(QIV_VK_OP_EXT_LAST + 1u) == 0);
}

TEST_CASE("QivVkReplyHeader and generated POD command codecs preserve exact wire layout", "[gfx][vk_codec]") {
    using qiv::gfx::VkWireReader;
    using qiv::gfx::VkWireWriter;

    VkWireWriter rw;
    QivVkPodCmdSetLineWidth lw{};
    lw.lineWidth = 2.5f;
    QivVkPodCmdSetDepthBias db{};
    db.depthBiasConstantFactor = 1.25f;
    db.depthBiasClamp = 0.5f;
    db.depthBiasSlopeFactor = -1.0f;
    QivVkPodCmdWriteTimestamp ts{};
    ts.pipelineStage = 0x00000400u;
    ts.queryPool = 0x1122334455667788ULL;
    ts.query = 3u;

    REQUIRE(rw.write_pod(lw));
    REQUIRE(rw.write_pod(db));
    REQUIRE(rw.write_pod(ts));
    const std::vector<uint8_t> reply = rw.finish_reply(0 /* VK_SUCCESS */, 88ULL);
    REQUIRE(reply.size() == sizeof(QivVkReplyHeader) + sizeof(lw) + sizeof(db) + sizeof(ts));

    QivVkReplyHeader rhdr{};
    auto rr = VkWireReader::open_reply(reply, rhdr);
    REQUIRE(rr.has_value());
    REQUIRE(rhdr.vk_result == 0);
    REQUIRE(rhdr.serial == 88ULL);
    REQUIRE(rhdr.payload_bytes == sizeof(lw) + sizeof(db) + sizeof(ts));

    QivVkPodCmdSetLineWidth lw_out{};
    QivVkPodCmdSetDepthBias db_out{};
    QivVkPodCmdWriteTimestamp ts_out{};
    REQUIRE(rr->read_pod(lw_out));
    REQUIRE(rr->read_pod(db_out));
    REQUIRE(rr->read_pod(ts_out));
    REQUIRE(lw_out.lineWidth == 2.5f);
    REQUIRE(db_out.depthBiasSlopeFactor == -1.0f);
    REQUIRE(ts_out.queryPool == 0x1122334455667788ULL);
    REQUIRE(ts_out.query == 3u);
    REQUIRE(rr->at_end());

    // Reject truncated/oversized reply headers.
    std::vector<uint8_t> bad_reply(sizeof(QivVkReplyHeader), 0u);
    QivVkReplyHeader bad_rhdr{};
    bad_rhdr.payload_bytes = qiv::gfx::kMaxVkReplyPayloadBytes + 1u;
    std::memcpy(bad_reply.data(), &bad_rhdr, sizeof(bad_rhdr));
    REQUIRE_FALSE(VkWireReader::open_reply(bad_reply, rhdr).has_value());

    bad_rhdr.payload_bytes = 64u;
    std::memcpy(bad_reply.data(), &bad_rhdr, sizeof(bad_rhdr));
    REQUIRE_FALSE(VkWireReader::open_reply(bad_reply, rhdr).has_value());
}

TEST_CASE("VkWireWriter raw substreams, empty slices, strings, and Vulkan 1.3 opcodes work cleanly", "[gfx][vk_codec]") {
    using qiv::gfx::VkWireReader;
    using qiv::gfx::VkWireWriter;

    // Raw substream mode (used by command-buffer blob recording).
    VkWireWriter raw(/*reserve_packet_header=*/false);
    REQUIRE(raw.write_bytes(nullptr, 0u));
    const std::vector<uint32_t> empty_vec;
    REQUIRE(raw.write_array<uint32_t>(empty_vec));
    REQUIRE(raw.write_string("QivPipelineMarker"));
    const std::vector<uint8_t> blob = raw.take_raw();

    VkWireReader rr(blob);
    std::span<const uint8_t> empty_slice;
    REQUIRE(rr.read_bytes(empty_slice));
    REQUIRE(empty_slice.empty());
    auto empty_arr = rr.read_array<uint32_t>(16u);
    REQUIRE(empty_arr.has_value());
    REQUIRE(empty_arr->empty());
    std::string_view marker;
    REQUIRE(rr.read_string(marker, 64u));
    REQUIRE(marker == "QivPipelineMarker");
    REQUIRE(rr.at_end());

    // read_bytes enforces max_bytes cap cleanly.
    VkWireWriter cap_w;
    const std::array<uint8_t, 16> data16{};
    REQUIRE(cap_w.write_bytes(data16));
    const auto cap_pkt = cap_w.finish_packet(QIV_VK_OP_QIV_CMD_BUFFER_BLOB, 1ULL);
    QivVkPacketHeader hdr{};
    auto cap_r = VkWireReader::open_packet(cap_pkt, hdr);
    REQUIRE(cap_r.has_value());
    REQUIRE_FALSE(cap_r->read_bytes(8u).has_value());

    // finish_packet rejects invalid opcodes cleanly.
    VkWireWriter bad_op_w;
    REQUIRE(bad_op_w.write_pod<uint32_t>(1u));
    REQUIRE(bad_op_w.finish_packet(0xDEADBEEFu, 1ULL).empty());

    // Verify legacy opcode stability & Vulkan 1.3 KHR/EXT opcodes.
    REQUIRE(QIV_VK_OP_vkQueueSubmit == 20018u);
    REQUIRE(QIV_VK_OP_vkSignalSemaphoreKHR == 20232u);
    REQUIRE(qiv_vk_opcode_is_valid(QIV_VK_OP_vkCmdBeginRendering) != 0);
    REQUIRE(qiv_vk_opcode_is_valid(QIV_VK_OP_vkCmdBeginRenderingKHR) != 0);
    REQUIRE(qiv_vk_opcode_is_valid(QIV_VK_OP_vkCmdPipelineBarrier2KHR) != 0);
    REQUIRE(qiv_vk_opcode_is_valid(QIV_VK_OP_vkQueueSubmit2KHR) != 0);
    REQUIRE(qiv_vk_opcode_is_valid(QIV_VK_OP_vkCmdSetCullModeEXT) != 0);
    REQUIRE(qiv_vk_opcode_is_valid(QIV_VK_OP_vkCmdCopyBufferToImage2KHR) != 0);
}

TEST_CASE("Vulkan wire handshake pins protocol version, opcode-table hash, and workflow hygiene", "[gfx][vk_codec]") {
    static_assert(QIV_VK_WIRE_PROTOCOL_VERSION == 2u);
    static_assert(QIV_VK_OPCODE_TABLE_HASH != 0ULL);
    static_assert(qiv::gfx::kQivVkHostCapsVersion == 2u);
    static_assert(sizeof(QivVkHandshakeRequest) == 16u);
    static_assert(std::has_unique_object_representations_v<QivVkHandshakeRequest>);
    static_assert(sizeof(QivVkHostCapsPayload) == 592u);

    QivVkHandshakeRequest req{};
    REQUIRE(req.wire_protocol_version == QIV_VK_WIRE_PROTOCOL_VERSION);
    REQUIRE(req.reserved == 0u);
    REQUIRE(req.opcode_table_hash == QIV_VK_OPCODE_TABLE_HASH);

    qiv::gfx::VkWireWriter w;
    REQUIRE(w.write_pod(req));
    const auto pkt = w.finish_packet(QIV_VK_OP_QIV_QUERY_HOST_CAPS, 42ULL);
    QivVkPacketHeader hdr{};
    auto rr = qiv::gfx::VkWireReader::open_packet(pkt, hdr);
    REQUIRE(rr.has_value());
    QivVkHandshakeRequest out{};
    REQUIRE(rr->read_pod(out));
    REQUIRE(rr->at_end());
    REQUIRE(out.wire_protocol_version == QIV_VK_WIRE_PROTOCOL_VERSION);
    REQUIRE(out.opcode_table_hash == QIV_VK_OPCODE_TABLE_HASH);
}

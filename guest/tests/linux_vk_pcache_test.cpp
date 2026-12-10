// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Portable Linux ASan + UBSan verification harness for Vulkan 1.3 wire codecs
// (bounded reader/writer + malformed packet fuzzing) and Digitalis qiv_pcache.

#if __has_include(<vulkan/vulkan.h>)
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#endif

#include <qiv/gfx/vk_wire_codec.hpp>
#include "patches/digitalis/qiv_pcache.hpp"
#include "vk_qiv_opcodes.h"
#include "vk_qiv_pod_codecs.hpp"
#include "vk_qiv_wire.hpp"

#include <array>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <span>
#include <vector>

namespace {

uint32_t xorshift32(uint32_t& state) noexcept {
    state ^= state << 13;
    state ^= state >> 17;
    state ^= state << 5;
    return state;
}

void test_vk_wire_codec_roundtrip_and_bounds() {
    using qiv::gfx::VkWireReader;
    using qiv::gfx::VkWireWriter;

    QivVkHostCapsPayload caps{};
    caps.api_version = (1u << 22) | (3u << 12);
    caps.vendor_id = 0x1002u;
    caps.device_id = 0x744Cu;
    caps.feature_bits = qiv::gfx::kVkFeatMultiDrawIndirect | qiv::gfx::kVkFeatSamplerAnisotropy;
    caps.vk12_feature_bits = qiv::gfx::kVk12FeatTimelineSemaphore;
    caps.vk13_feature_bits = qiv::gfx::kVk13FeatDynamicRendering | qiv::gfx::kVk13FeatSynchronization2;
    caps.ext_bits = qiv::gfx::kVkExtDynamicRendering | qiv::gfx::kVkExtSynchronization2;
    caps.device_local_heap_bytes = 4ULL << 30;
    caps.host_visible_heap_bytes = 2ULL << 30;

    QivVkPodCmdSetCullMode cull{};
    cull.cullMode = 2u;
    QivVkPodCmdBindIndexBuffer idx{};
    idx.buffer = 0xAABBCCDDEEFF0011ULL;
    idx.offset = 512ULL;
    idx.indexType = 1u;

    const std::array<uint8_t, 7> payload = {1u, 3u, 5u, 7u, 9u, 11u, 13u};
    const std::array<uint64_t, 4> handles = {10ULL, 20ULL, 30ULL, 40ULL};

    VkWireWriter w;
    assert(w.write_pod(caps));
    assert(w.write_pod(cull));
    assert(w.write_pod(idx));
    assert(w.write_bytes(payload));
    assert(w.write_array<uint64_t>(handles));
    const std::vector<uint8_t> pkt = w.finish_packet(QIV_VK_OP_QIV_CMD_BUFFER_BLOB, 1234ULL);
    assert(pkt.size() >= sizeof(QivVkPacketHeader));

    QivVkPacketHeader hdr{};
    auto r = VkWireReader::open_packet(pkt, hdr);
    assert(r.has_value());
    assert(hdr.opcode == QIV_VK_OP_QIV_CMD_BUFFER_BLOB);
    assert(hdr.sync_id == 1234ULL);

    QivVkHostCapsPayload caps_out{};
    QivVkPodCmdSetCullMode cull_out{};
    QivVkPodCmdBindIndexBuffer idx_out{};
    std::span<const uint8_t> bytes_out;
    assert(r->read_pod(caps_out));
    assert(r->read_pod(cull_out));
    assert(r->read_pod(idx_out));
    assert(r->read_bytes(bytes_out));
    auto handles_out = r->read_array<uint64_t>(16u);
    assert(handles_out.has_value());
    assert(r->at_end());
    assert(std::memcmp(&caps, &caps_out, sizeof(caps)) == 0);
    assert(cull_out.cullMode == 2u);
    assert(idx_out.buffer == 0xAABBCCDDEEFF0011ULL);
    assert(bytes_out.size() == payload.size());
    assert((*handles_out)[3] == 40ULL);

    // Overflow & max_count bounds
    {
        VkWireWriter ovf;
        const uint64_t huge_count = (std::numeric_limits<uint64_t>::max() / sizeof(uint64_t)) + 1ULL;
        assert(ovf.write_pod<uint64_t>(huge_count));
        const auto ovf_pkt = ovf.finish_packet(QIV_VK_OP_QIV_MEMORY_UPLOAD, 5ULL);
        QivVkPacketHeader oh{};
        auto ordr = VkWireReader::open_packet(ovf_pkt, oh);
        assert(ordr.has_value());
        assert(!ordr->read_array<uint64_t>(std::numeric_limits<size_t>::max()).has_value());
    }
    {
        VkWireWriter cap_w;
        assert(cap_w.write_pod<uint64_t>(32ULL));
        const auto cap_pkt = cap_w.finish_packet(QIV_VK_OP_QIV_MEMORY_UPLOAD, 6ULL);
        QivVkPacketHeader ch{};
        auto cr = VkWireReader::open_packet(cap_pkt, ch);
        assert(cr.has_value());
        assert(!cr->read_array<uint32_t>(4u).has_value());
    }

    // Opcode bounds
    assert(qiv_vk_opcode_is_valid(QIV_VK_OP_QIV_QUERY_HOST_CAPS) != 0);
    assert(qiv_vk_opcode_is_valid(QIV_VK_OP_QIV_ACQUIRE_ANDROID_IMAGE) != 0);
    assert(qiv_vk_opcode_is_valid(QIV_VK_OP_EXT_BASE - 1u) == 0);
    assert(qiv_vk_opcode_is_valid(QIV_VK_OP_EXT_LAST + 1u) == 0);

    // Malformed wire packet fuzzing under ASan + UBSan
    uint32_t rng = 0x51A7BEEFu;
    std::vector<uint8_t> fuzz_buf;
    for (uint32_t iter = 0u; iter < 1000u; ++iter) {
        const size_t len = xorshift32(rng) % 256u;
        fuzz_buf.resize(len);
        for (size_t i = 0u; i < len; ++i) {
            fuzz_buf[i] = static_cast<uint8_t>(xorshift32(rng) & 0xFFu);
        }
        QivVkPacketHeader fh{};
        if (auto fr = VkWireReader::open_packet(fuzz_buf, fh)) {
            QivVkPodCmdDraw d{};
            (void)fr->read_pod(d);
            std::span<const uint8_t> s;
            (void)fr->read_bytes(s, 4096u);
            (void)fr->read_array<uint32_t>(64u);
        }
        QivVkReplyHeader rh{};
        if (auto rr = VkWireReader::open_reply(fuzz_buf, rh)) {
            uint64_t val = 0ULL;
            (void)rr->read_pod(val);
            (void)rr->read_array<uint64_t>(64u);
        }
    }
}

void test_pcache_v2_hot_registry_asan() {
    using qiv::pcache::HotPcRegistry;
    using qiv::pcache::PcacheEntry;
    using qiv::pcache::PcacheLoadStatus;
    using qiv::pcache::QivPcacheHeader;

    static_assert(qiv::pcache::kPcacheVersion == 2u);
    static_assert(qiv::pcache::kMaxPcacheEntriesPerLib == 4096u);
    static_assert(qiv::pcache::kPcacheFlagHotGear2 == 1u);

    const uint64_t fp = qiv::pcache::compute_library_fingerprint("/data/app/libgame.so", 4096ULL, 12345ULL);
    assert(fp != 0ULL);
    const std::vector<PcacheEntry> entries = {
        {0x1000ULL, 16u, qiv::pcache::kPcacheFlagHotGear2},
        {0x2400ULL, 32u, qiv::pcache::kPcacheFlagHotGear2},
    };
    const auto blob = qiv::pcache::serialize_pcache(fp, entries);
    std::vector<PcacheEntry> loaded;
    assert(qiv::pcache::validate_and_load_pcache(blob.data(), blob.size(), fp, loaded) == PcacheLoadStatus::Hit);
    assert(loaded.size() == 2u);
    assert(qiv::pcache::validate_and_load_pcache(blob.data(), blob.size(), fp ^ 1ULL, loaded) == PcacheLoadStatus::Miss);

    // Stale v1 header -> Corrupt
    auto stale_v1 = blob;
    QivPcacheHeader hdr{};
    std::memcpy(&hdr, stale_v1.data(), sizeof(hdr));
    hdr.version = 1u;
    std::memcpy(stale_v1.data(), &hdr, sizeof(hdr));
    assert(qiv::pcache::validate_and_load_pcache(stale_v1.data(), stale_v1.size(), fp, loaded) ==
           PcacheLoadStatus::Corrupt);

    // Bitflipped v2 payload -> Corrupt
    auto corrupt = blob;
    corrupt.back() ^= 0x5Au;
    assert(qiv::pcache::validate_and_load_pcache(corrupt.data(), corrupt.size(), fp, loaded) ==
           PcacheLoadStatus::Corrupt);

    // ASLR relocation round-trip: record at 0x7000'0000, reload at 0x7F00'0000.
    constexpr uint64_t kColdBase = 0x7000'0000ULL;
    constexpr uint64_t kWarmBase = 0x7F00'0000ULL;
    constexpr uint64_t kLibSpan = 0x0010'0000ULL;
    HotPcRegistry cold_reg;
    cold_reg.register_library("/data/app/libgame.so", kColdBase, kColdBase + kLibSpan, fp, {});
    assert(cold_reg.record_hot_pc(kColdBase + 0x1000ULL));
    assert(!cold_reg.record_hot_pc(kColdBase + 0x1000ULL)); // Dedup
    assert(cold_reg.record_hot_pc(kColdBase + 0x2400ULL));
    assert(!cold_reg.record_hot_pc(kColdBase + kLibSpan)); // OOB
    const auto cold_entries = cold_reg.export_entries("/data/app/libgame.so");
    assert(cold_entries.size() == 2u);
    const auto v2_blob = qiv::pcache::serialize_pcache(fp, cold_entries);
    std::vector<PcacheEntry> warm_entries;
    assert(qiv::pcache::validate_and_load_pcache(v2_blob.data(), v2_blob.size(), fp, warm_entries) ==
           PcacheLoadStatus::Hit);

    HotPcRegistry warm_reg;
    warm_reg.register_library("/data/app/libgame.so", kWarmBase, kWarmBase + kLibSpan, fp, warm_entries);
    assert(warm_reg.warm_promotion_count() == 0ULL);
    assert(warm_reg.is_known_hot_pc(kWarmBase + 0x1000ULL));
    assert(warm_reg.is_known_hot_pc(kWarmBase + 0x2400ULL));
    assert(!warm_reg.is_known_hot_pc(kWarmBase + 0x1004ULL));
    assert(!warm_reg.is_known_hot_pc(kColdBase + 0x1000ULL));
    assert(warm_reg.warm_promotion_count() == 2ULL);

    // Clamping > 4096 unique PCs + periodic flush every 64 new entries under ASan/UBSan.
    constexpr uint64_t kClampBase = 0x7100'0000ULL;
    constexpr uint64_t kClampSpan = 0x0100'0000ULL;
    HotPcRegistry clamp_reg;
    clamp_reg.register_library("/data/app/libclamp.so", kClampBase, kClampBase + kClampSpan, fp ^ 7ULL, {});
    size_t flushes = 0u;
    std::vector<PcacheEntry> snap;
    for (uint64_t i = 0u; i < 4500u; ++i) {
        const bool ok = clamp_reg.record_hot_pc(kClampBase + i * 4ULL, &snap);
        if (i < qiv::pcache::kMaxPcacheEntriesPerLib) {
            assert(ok);
            if (((i + 1u) % 64u) == 0u) {
                ++flushes;
                assert(snap.size() == i + 1u);
            } else {
                assert(snap.empty());
            }
        } else {
            assert(!ok);
            assert(snap.empty());
        }
    }
    assert(flushes == qiv::pcache::kMaxPcacheEntriesPerLib / 64u);
    assert(clamp_reg.export_entries("/data/app/libclamp.so").size() == qiv::pcache::kMaxPcacheEntriesPerLib);

    // /proc/self/maps parser bounds + malformed input check under ASan/UBSan.
    constexpr std::string_view kMaps =
        "malformed-line\n"
        "7f10000000-7f10010000 r--p 00000000 fd:01 1 /data/app/libgame.so\n"
        "7f10010000-7f10090000 r-xp 00010000 fd:01 1 /data/app/libgame.so\n"
        "zzzz-yyyy r-xp 00000000 00:00 0 /data/app/libgame.so\n";
    uint64_t base_out = 0ULL;
    uint64_t size_out = 0ULL;
    assert(qiv::pcache::parse_proc_maps_exec_range(kMaps, "/data/app/libgame.so", base_out, size_out));
    assert(base_out == 0x7F10010000ULL);
    assert(size_out == 0x00080000ULL);
}

} // namespace

int main() {
    test_vk_wire_codec_roundtrip_and_bounds();
    test_pcache_v2_hot_registry_asan();
#ifdef VULKAN_H_
    {
        qiv::gfx::QivVkDispatchTable tbl{};
        assert(tbl.vkQueueSubmit == nullptr);
        assert(tbl.vkCmdBeginRendering == nullptr);
    }
#endif
    std::printf("[Linux VkCodec+Pcache ASan/UBSan] PASSED (codec round-trip + fuzz + pcache)\n");
    return 0;
}
